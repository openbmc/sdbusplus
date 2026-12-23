#include <systemd/sd-bus.h>

#include <boost/asio/io_context.hpp>
#include <sdbusplus/asio/connection.hpp>
#include <sdbusplus/asio/object_server.hpp>
#include <sdbusplus/bus.hpp>
#include <sdbusplus/bus/match.hpp>
#include <sdbusplus/message.hpp>
#include <sdbusplus/sdbus.hpp>

#include <any>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__) ||           \
    defined(__SANITIZE_MEMORY__)
#define SDBUSPLUS_TEST_HAS_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) ||     \
    __has_feature(memory_sanitizer)
#define SDBUSPLUS_TEST_HAS_SANITIZER 1
#endif
#endif

namespace
{

#ifndef SDBUSPLUS_TEST_HAS_SANITIZER
std::atomic<bool> gTrackAlloc{false};
std::atomic<std::size_t> gOrdinaryNewCalls{0};

// Tracks ordinary C++ operator new / new[] calls only (aligned new and
// libsystemd C allocations bypass these hooks).
struct ScopedOrdinaryNewCounter
{
    std::size_t calls = 0;
    bool active = false;

    ~ScopedOrdinaryNewCounter()
    {
        if (active)
        {
            stop();
        }
    }

    void start()
    {
        gOrdinaryNewCalls.store(0, std::memory_order_relaxed);
        gTrackAlloc.store(true, std::memory_order_seq_cst);
        active = true;
    }

    void stop()
    {
        gTrackAlloc.store(false, std::memory_order_seq_cst);
        calls = gOrdinaryNewCalls.load(std::memory_order_relaxed);
        active = false;
    }
};
#endif

struct SdBusCloser
{
    void operator()(sd_bus* b) const noexcept
    {
        if (b != nullptr)
        {
            sd_bus_close_unref(b);
        }
    }
};

using UniqueSdBus = std::unique_ptr<sd_bus, SdBusCloser>;

struct SdBusErrorGuard
{
    sd_bus_error err = SD_BUS_ERROR_NULL;
    ~SdBusErrorGuard()
    {
        sd_bus_error_free(&err);
    }
};

class VtableCaptureSdBus : public sdbusplus::SdBusImpl
{
  public:
    struct PropEntry
    {
        std::string name;
        sd_bus_property_get_t getter = nullptr;
        sd_bus_property_set_t setter = nullptr;
        void* userdata = nullptr;
    };

    bool suppressEmit = false;
    uint64_t emitCount = 0;
    std::vector<PropEntry> props;

    int sd_bus_emit_properties_changed_strv(sd_bus* bus, const char* path,
                                            const char* interface,
                                            const char** names) override
    {
        ++emitCount;
        if (suppressEmit)
        {
            return 0;
        }
        return sdbusplus::SdBusImpl::sd_bus_emit_properties_changed_strv(
            bus, path, interface, names);
    }

    int sd_bus_add_object_vtable(sd_bus* bus, sd_bus_slot** slot,
                                 const char* path, const char* interface,
                                 const sd_bus_vtable* vtable,
                                 void* userdata) override
    {
        for (std::size_t i = 0;; ++i)
        {
            const auto& e = vtable[i];
            if (e.type == _SD_BUS_VTABLE_END)
            {
                break;
            }
            if (e.type == _SD_BUS_VTABLE_PROPERTY ||
                e.type == _SD_BUS_VTABLE_WRITABLE_PROPERTY)
            {
                PropEntry pe;
                pe.name = e.x.property.member;
                pe.getter = e.x.property.get;
                pe.setter = e.x.property.set;
                pe.userdata = reinterpret_cast<void*>(e.x.property.offset);
                props.push_back(std::move(pe));
            }
        }
        return sdbusplus::SdBusImpl::sd_bus_add_object_vtable(
            bus, slot, path, interface, vtable, userdata);
    }

    const PropEntry* findProp(std::string_view name) const
    {
        for (const auto& p : props)
        {
            if (p.name == name)
            {
                return &p;
            }
        }
        return nullptr;
    }
};

std::vector<std::string> makeEndpoints(std::size_t n, int tag)
{
    std::vector<std::string> v;
    v.reserve(n);
    for (std::size_t i = 0; i < n; ++i)
    {
        v.push_back("/xyz/openbmc_project/inventory/system/chassis/Slot" +
                    std::to_string((i % 8) + 1) + "/sensor_" +
                    std::to_string(tag) + "_" + std::to_string(i));
    }
    return v;
}

sdbusplus::message_t makeSignalMsg(sd_bus* rawBus, const char* path,
                                   const char* iface, const char* member)
{
    sd_bus_message* raw = nullptr;
    int r = sd_bus_message_new_signal(rawBus, &raw, path, iface, member);
    EXPECT_GE(r, 0);
    return sdbusplus::message_t(raw, std::false_type{});
}

template <typename T>
T readViaGetter(sd_bus* rawBus, const VtableCaptureSdBus::PropEntry& pe)
{
    auto msg = makeSignalMsg(rawBus, "/test/get", "org.test.Get", "Reply");
    SdBusErrorGuard err;
    int gr = pe.getter(rawBus, "/test/obj", "org.test.Iface", pe.name.c_str(),
                       msg.get(), pe.userdata, &err.err);
    EXPECT_EQ(gr, 1);
    EXPECT_GE(sd_bus_message_seal(msg.get(), 1, 0), 0);
    EXPECT_GE(sd_bus_message_rewind(msg.get(), 1), 0);
    T out{};
    msg.read(out);
    return out;
}

template <typename T>
int writeViaSetter(sd_bus* rawBus, const VtableCaptureSdBus::PropEntry& pe,
                   const T& val)
{
    auto msg = makeSignalMsg(rawBus, "/test/set", "org.test.Set", "Val");
    msg.append(val);
    EXPECT_GE(sd_bus_message_seal(msg.get(), 1, 0), 0);
    EXPECT_GE(sd_bus_message_rewind(msg.get(), 1), 0);
    SdBusErrorGuard err;
    return pe.setter(rawBus, "/test/obj", "org.test.Iface", pe.name.c_str(),
                     msg.get(), pe.userdata, &err.err);
}

class ObjectServerPropertyTest : public ::testing::Test
{
  protected:
    static constexpr auto objPath = "/xyz/openbmc_project/sdbusplus/test/Obj";
    static constexpr auto ifaceName =
        "xyz.openbmc_project.sdbusplus.test.ObjectServer";

    VtableCaptureSdBus sdbus_;
    boost::asio::io_context io_;
    UniqueSdBus busGuard_;
    std::shared_ptr<sdbusplus::asio::connection> conn_;
    std::unique_ptr<sdbusplus::asio::object_server> server_;

    void SetUp() override
    {
        sd_bus* rawBus = nullptr;
        ASSERT_GE(sd_bus_open_user(&rawBus), 0);
        busGuard_.reset(rawBus);
        conn_ = std::make_shared<sdbusplus::asio::connection>(
            io_, sdbusplus::bus_t(busGuard_.get(), &sdbus_));
        server_ = std::make_unique<sdbusplus::asio::object_server>(conn_, true);
    }

    void TearDown() override
    {
        server_.reset();
        conn_.reset();
        busGuard_.reset();
    }
};

} // namespace

#ifndef SDBUSPLUS_TEST_HAS_SANITIZER
[[gnu::noinline]] void* operator new(std::size_t sz)
{
    if (gTrackAlloc.load(std::memory_order_relaxed))
    {
        gOrdinaryNewCalls.fetch_add(1, std::memory_order_relaxed);
    }
    if (sz == 0)
    {
        sz = 1;
    }
    void* p = std::malloc(sz);
    if (!p)
    {
        throw std::bad_alloc();
    }
    return p;
}

[[gnu::noinline]] void* operator new[](std::size_t sz)
{
    if (gTrackAlloc.load(std::memory_order_relaxed))
    {
        gOrdinaryNewCalls.fetch_add(1, std::memory_order_relaxed);
    }
    if (sz == 0)
    {
        sz = 1;
    }
    void* p = std::malloc(sz);
    if (!p)
    {
        throw std::bad_alloc();
    }
    return p;
}

[[gnu::noinline]] void operator delete(void* p) noexcept
{
    std::free(p);
}

[[gnu::noinline]] void operator delete(void* p, std::size_t) noexcept
{
    std::free(p);
}

[[gnu::noinline]] void operator delete[](void* p) noexcept
{
    std::free(p);
}

[[gnu::noinline]] void operator delete[](void* p, std::size_t) noexcept
{
    std::free(p);
}
#endif

TEST_F(ObjectServerPropertyTest, ZeroOrdinaryNewVectorStringSetAndGet)
{
    using Vec = std::vector<std::string>;
    static_assert(sdbusplus::asio::details::can_skip_assign_on_equal_v<Vec>);
    static_assert(
        sdbusplus::asio::details::can_skip_assign_on_equal_v<std::string>);
    static_assert(
        sdbusplus::asio::details::can_skip_assign_on_equal_v<int32_t>);
    static_assert(
        !sdbusplus::asio::details::can_skip_assign_on_equal_v<double>);
    static_assert(!sdbusplus::asio::details::can_skip_assign_on_equal_v<
                  std::string_view>);
    static_assert(
        !sdbusplus::asio::details::can_skip_assign_on_equal_v<const char*>);
    static_assert(!sdbusplus::asio::details::can_skip_assign_on_equal_v<
                  Vec::value_type*>);

    const std::string propName = "Endpoints";
    const Vec endpointsA = makeEndpoints(200, 1);
    const Vec endpointsB = makeEndpoints(200, 2);

    auto iface = server_->add_interface(objPath, ifaceName);
    ASSERT_TRUE(iface->register_property(
        propName, endpointsA, sdbusplus::asio::PropertyPermission::readWrite));
    ASSERT_TRUE(iface->initialize(true));

    const auto* pe = sdbus_.findProp(propName);
    ASSERT_NE(pe, nullptr);
    sdbus_.suppressEmit = true;

    auto msg =
        makeSignalMsg(busGuard_.get(), "/test/get", "org.test.Get", "Reply");
    ASSERT_NE(msg.get(), nullptr);
    SdBusErrorGuard err;

#ifndef SDBUSPLUS_TEST_HAS_SANITIZER
    ScopedOrdinaryNewCounter counter;

    sdbus_.emitCount = 0;
    counter.start();
    bool unchangedRet = iface->set_property(propName, endpointsA);
    bool unchangedOnlyRet =
        iface->set_property<Vec, true>(propName, endpointsA);
    counter.stop();
    EXPECT_TRUE(unchangedRet);
    EXPECT_FALSE(unchangedOnlyRet);
    EXPECT_EQ(sdbus_.emitCount, 0u);
    EXPECT_EQ(counter.calls, 0u);

    sdbus_.emitCount = 0;
    counter.start();
    bool changedRet = iface->set_property(propName, endpointsB);
    counter.stop();
    EXPECT_TRUE(changedRet);
    EXPECT_EQ(sdbus_.emitCount, 1u);
    EXPECT_EQ(counter.calls, 0u);

    counter.start();
    int gr = pe->getter(busGuard_.get(), objPath, ifaceName, propName.c_str(),
                        msg.get(), pe->userdata, &err.err);
    counter.stop();
    EXPECT_EQ(gr, 1);
    EXPECT_EQ(counter.calls, 0u);
#else
    sdbus_.emitCount = 0;
    EXPECT_TRUE(iface->set_property(propName, endpointsA));
    EXPECT_FALSE((iface->set_property<Vec, true>(propName, endpointsA)));
    EXPECT_EQ(sdbus_.emitCount, 0u);
    EXPECT_TRUE(iface->set_property(propName, endpointsB));
    EXPECT_EQ(sdbus_.emitCount, 1u);
    EXPECT_EQ(pe->getter(busGuard_.get(), objPath, ifaceName, propName.c_str(),
                         msg.get(), pe->userdata, &err.err),
              1);
#endif
    ASSERT_GE(sd_bus_message_seal(msg.get(), 1, 0), 0);
    ASSERT_GE(sd_bus_message_rewind(msg.get(), 1), 0);
    Vec got;
    msg.read(got);
    EXPECT_EQ(got, endpointsB);
}

TEST_F(ObjectServerPropertyTest, ZeroOrdinaryNewDoubleSetAndGet)
{
    auto iface = server_->add_interface(objPath, ifaceName);
    ASSERT_TRUE(iface->register_property(
        "Value", 1.25, sdbusplus::asio::PropertyPermission::readWrite));
    ASSERT_TRUE(iface->initialize(true));

    const auto* pe = sdbus_.findProp("Value");
    ASSERT_NE(pe, nullptr);
    sdbus_.suppressEmit = true;

    auto msg =
        makeSignalMsg(busGuard_.get(), "/test/get", "org.test.Get", "Reply");
    ASSERT_NE(msg.get(), nullptr);
    SdBusErrorGuard err;

#ifndef SDBUSPLUS_TEST_HAS_SANITIZER
    ScopedOrdinaryNewCounter counter;

    sdbus_.emitCount = 0;
    counter.start();
    bool unchangedRet = iface->set_property<double, true>("Value", 1.25);
    bool changedRet = iface->set_property("Value", 2.5);
    int gr = pe->getter(busGuard_.get(), objPath, ifaceName, "Value", msg.get(),
                        pe->userdata, &err.err);
    counter.stop();
    EXPECT_FALSE(unchangedRet);
    EXPECT_TRUE(changedRet);
    EXPECT_EQ(sdbus_.emitCount, 1u);
    EXPECT_EQ(gr, 1);
    EXPECT_EQ(counter.calls, 0u);
#else
    sdbus_.emitCount = 0;
    EXPECT_FALSE((iface->set_property<double, true>("Value", 1.25)));
    EXPECT_TRUE(iface->set_property("Value", 2.5));
    EXPECT_EQ(sdbus_.emitCount, 1u);
    EXPECT_EQ(pe->getter(busGuard_.get(), objPath, ifaceName, "Value",
                         msg.get(), pe->userdata, &err.err),
              1);
#endif
    ASSERT_GE(sd_bus_message_seal(msg.get(), 1, 0), 0);
    ASSERT_GE(sd_bus_message_rewind(msg.get(), 1), 0);
    double got = 0.0;
    msg.read(got);
    EXPECT_DOUBLE_EQ(got, 2.5);
}

TEST_F(ObjectServerPropertyTest, SignedZeroPreservedValueAndMessagePaths)
{
    auto iface = server_->add_interface(objPath, ifaceName);
    ASSERT_TRUE(iface->register_property(
        "SignedZero", +0.0, sdbusplus::asio::PropertyPermission::readWrite));
    ASSERT_TRUE(iface->initialize(true));

    const auto* pe = sdbus_.findProp("SignedZero");
    ASSERT_NE(pe, nullptr);
    sdbus_.emitCount = 0;

    EXPECT_TRUE(iface->set_property("SignedZero", -0.0));
    EXPECT_FALSE((iface->set_property<double, true>("SignedZero", -0.0)));
    EXPECT_EQ(sdbus_.emitCount, 0u);
    double val = readViaGetter<double>(busGuard_.get(), *pe);
    EXPECT_EQ(val, 0.0);
    EXPECT_TRUE(std::signbit(val));

    EXPECT_TRUE(iface->set_property("SignedZero", +0.0));
    EXPECT_EQ(sdbus_.emitCount, 0u);
    val = readViaGetter<double>(busGuard_.get(), *pe);
    EXPECT_EQ(val, 0.0);
    EXPECT_FALSE(std::signbit(val));

    EXPECT_EQ(writeViaSetter<double>(busGuard_.get(), *pe, -0.0), 1);
    EXPECT_EQ(sdbus_.emitCount, 0u);
    val = readViaGetter<double>(busGuard_.get(), *pe);
    EXPECT_EQ(val, 0.0);
    EXPECT_TRUE(std::signbit(val));

    EXPECT_EQ(writeViaSetter<double>(busGuard_.get(), *pe, +0.0), 1);
    EXPECT_EQ(sdbus_.emitCount, 0u);
    val = readViaGetter<double>(busGuard_.get(), *pe);
    EXPECT_EQ(val, 0.0);
    EXPECT_FALSE(std::signbit(val));
}

TEST_F(ObjectServerPropertyTest, CompositeSignedZeroAndStringViewPreserved)
{
    using VecD = std::vector<double>;
    using VarD = std::variant<std::string, double>;

    const std::string bufA = "same";
    const std::string bufB = "same";
    const std::string_view viewA = bufA;
    const std::string_view viewB = bufB;

    auto iface = server_->add_interface(objPath, ifaceName);
    ASSERT_TRUE(iface->register_property(
        "VecZero", VecD{+0.0}, sdbusplus::asio::PropertyPermission::readWrite));
    ASSERT_TRUE(iface->register_property(
        "VarZero", VarD{+0.0}, sdbusplus::asio::PropertyPermission::readWrite));
    ASSERT_TRUE(iface->register_property(
        "ViewProp", viewA, sdbusplus::asio::PropertyPermission::readOnly));
    ASSERT_TRUE(iface->initialize(true));

    const auto* peVec = sdbus_.findProp("VecZero");
    const auto* peVar = sdbus_.findProp("VarZero");
    const auto* peView = sdbus_.findProp("ViewProp");
    ASSERT_NE(peVec, nullptr);
    ASSERT_NE(peVar, nullptr);
    ASSERT_NE(peView, nullptr);

    sdbus_.emitCount = 0;
    EXPECT_TRUE(iface->set_property("VecZero", VecD{-0.0}));
    EXPECT_EQ(sdbus_.emitCount, 0u);
    EXPECT_TRUE(
        std::signbit(readViaGetter<VecD>(busGuard_.get(), *peVec).at(0)));
    EXPECT_EQ(writeViaSetter<VecD>(busGuard_.get(), *peVec, VecD{+0.0}), 1);
    EXPECT_EQ(sdbus_.emitCount, 0u);
    EXPECT_FALSE(
        std::signbit(readViaGetter<VecD>(busGuard_.get(), *peVec).at(0)));

    EXPECT_TRUE(iface->set_property("VarZero", VarD{-0.0}));
    EXPECT_EQ(sdbus_.emitCount, 0u);
    EXPECT_TRUE(std::signbit(
        std::get<double>(readViaGetter<VarD>(busGuard_.get(), *peVar))));
    EXPECT_EQ(writeViaSetter<VarD>(busGuard_.get(), *peVar, VarD{+0.0}), 1);
    EXPECT_EQ(sdbus_.emitCount, 0u);
    EXPECT_FALSE(std::signbit(
        std::get<double>(readViaGetter<VarD>(busGuard_.get(), *peVar))));

    // Verify equal-content std::string_view still rebinds to bufB instead of
    // keeping a pointer to bufA.
    std::string_view captured;
    EXPECT_FALSE(
        (iface->set_property<std::string_view, true>("ViewProp", viewB)));
    EXPECT_EQ(sdbus_.emitCount, 0u);
    // Re-check via a dedicated callback_set_value_default_instance so we can
    // inspect the stored pointer identity directly.
    auto storedView = std::make_shared<std::string_view>(viewA);
    sdbusplus::asio::callback_set_value_default_instance<std::string_view>
        viewSetter(storedView);
    EXPECT_EQ(
        viewSetter(
            std::addressof(viewB),
            sdbusplus::asio::details::property_type_tag<std::string_view>()),
        sdbusplus::asio::SetPropertyReturnValue::sameValueUpdated);
    captured = *storedView;
    EXPECT_EQ(captured.data(), bufB.data());
}

TEST_F(ObjectServerPropertyTest, NaNBehaviourMatchesOriginal)
{
    const double nanVal = std::numeric_limits<double>::quiet_NaN();
    auto iface = server_->add_interface(objPath, ifaceName);
    ASSERT_TRUE(iface->register_property(
        "NanProp", 1.0, sdbusplus::asio::PropertyPermission::readWrite));
    ASSERT_TRUE(iface->initialize(true));

    const auto* pe = sdbus_.findProp("NanProp");
    ASSERT_NE(pe, nullptr);
    sdbus_.emitCount = 0;

    EXPECT_TRUE(iface->set_property("NanProp", nanVal));
    EXPECT_EQ(sdbus_.emitCount, 1u);
    EXPECT_TRUE(std::isnan(readViaGetter<double>(busGuard_.get(), *pe)));

    EXPECT_TRUE((iface->set_property<double, true>("NanProp", nanVal)));
    EXPECT_EQ(sdbus_.emitCount, 2u);
    EXPECT_TRUE(std::isnan(readViaGetter<double>(busGuard_.get(), *pe)));

    EXPECT_EQ(writeViaSetter<double>(busGuard_.get(), *pe, nanVal), 1);
    EXPECT_EQ(sdbus_.emitCount, 3u);
    EXPECT_TRUE(std::isnan(readViaGetter<double>(busGuard_.get(), *pe)));

    EXPECT_TRUE((iface->set_property<double, true>("NanProp", 12.5)));
    EXPECT_EQ(sdbus_.emitCount, 4u);
    EXPECT_DOUBLE_EQ(readViaGetter<double>(busGuard_.get(), *pe), 12.5);
}

int sampleFunction()
{
    return 1;
}

TEST_F(ObjectServerPropertyTest, DecaysVolatileFunctionAndStringLiteralInputs)
{
    auto iface = server_->add_interface(objPath, ifaceName);
    ASSERT_TRUE(iface->register_property(
        "Value", 0.0, sdbusplus::asio::PropertyPermission::readWrite));
    ASSERT_TRUE(iface->register_property(
        "Cstr", static_cast<const char*>("init"),
        sdbusplus::asio::PropertyPermission::readWrite));
    ASSERT_TRUE(iface->initialize(true));

    const auto* peVal = sdbus_.findProp("Value");
    const auto* peCstr = sdbus_.findProp("Cstr");
    ASSERT_NE(peVal, nullptr);
    ASSERT_NE(peCstr, nullptr);

    volatile double v = 9.75;
    EXPECT_TRUE(iface->set_property("Value", v));
    EXPECT_DOUBLE_EQ(readViaGetter<double>(busGuard_.get(), *peVal), 9.75);

    v = 11.25;
    EXPECT_TRUE((iface->set_property<volatile double&>("Value", v)));
    EXPECT_DOUBLE_EQ(readViaGetter<double>(busGuard_.get(), *peVal), 11.25);

    const volatile double cv = 13.5;
    EXPECT_TRUE((iface->set_property<const volatile double&>("Value", cv)));
    EXPECT_DOUBLE_EQ(readViaGetter<double>(busGuard_.get(), *peVal), 13.5);

    double plain = 15.0;
    EXPECT_TRUE((iface->set_property<double&>("Value", plain)));
    EXPECT_DOUBLE_EQ(readViaGetter<double>(busGuard_.get(), *peVal), 15.0);

    EXPECT_TRUE(iface->set_property("Cstr", "updated"));
    EXPECT_EQ(readViaGetter<std::string>(busGuard_.get(), *peCstr), "updated");

    EXPECT_TRUE((iface->set_property<const char (&)[7]>("Cstr", "reflit")));
    EXPECT_EQ(readViaGetter<std::string>(busGuard_.get(), *peCstr), "reflit");

    EXPECT_THROW(iface->set_property("Value", sampleFunction),
                 std::bad_any_cast);
    EXPECT_THROW((iface->set_property<int (&)()>("Value", sampleFunction)),
                 std::bad_any_cast);
}

TEST_F(ObjectServerPropertyTest, TypeMismatchThrowsBadAnyCast)
{
    auto iface = server_->add_interface(objPath, ifaceName);
    ASSERT_TRUE(iface->register_property(
        "Value", 1.0, sdbusplus::asio::PropertyPermission::readWrite));
    ASSERT_TRUE(iface->register_property_r(
        "ReadOnlyCustom", 2.0, sdbusplus::vtable::property_::emits_change,
        [](const double& cur) { return cur; }));
    ASSERT_TRUE(iface->register_property(
        "CustomSet", 3.0, [](const double& req, double& prop) {
            prop = req;
            return true;
        }));
    ASSERT_TRUE(iface->initialize(true));

    EXPECT_THROW(iface->set_property("Value", std::string("bad")),
                 std::bad_any_cast);
    EXPECT_THROW(iface->set_property("Value", int32_t{7}), std::bad_any_cast);
    EXPECT_THROW(iface->set_property("ReadOnlyCustom", int32_t{7}),
                 std::bad_any_cast);
    EXPECT_THROW(iface->set_property("CustomSet", int32_t{7}),
                 std::bad_any_cast);
}

TEST_F(ObjectServerPropertyTest, ExplicitStdAnyCompatibility)
{
    auto iface = server_->add_interface(objPath, ifaceName);
    ASSERT_TRUE(iface->register_property(
        "Value", 1.0, sdbusplus::asio::PropertyPermission::readWrite));
    ASSERT_TRUE(iface->register_property(
        "CustomSet", 2.0, [](const double& req, double& prop) {
            prop = req;
            return true;
        }));
    ASSERT_TRUE(iface->initialize(true));

    const auto* peVal = sdbus_.findProp("Value");
    const auto* peCustom = sdbus_.findProp("CustomSet");
    ASSERT_NE(peVal, nullptr);
    ASSERT_NE(peCustom, nullptr);
    sdbus_.emitCount = 0;

    EXPECT_TRUE(iface->set_property("Value", std::any(77.25)));
    EXPECT_EQ(sdbus_.emitCount, 1u);
    EXPECT_DOUBLE_EQ(readViaGetter<double>(busGuard_.get(), *peVal), 77.25);
    EXPECT_THROW(iface->set_property("Value", std::any(int32_t{9})),
                 std::bad_any_cast);
    EXPECT_THROW(iface->set_property("Value", std::any{}), std::bad_any_cast);

    EXPECT_TRUE(iface->set_property("CustomSet", std::any(42.5)));
    EXPECT_EQ(sdbus_.emitCount, 2u);
    EXPECT_DOUBLE_EQ(readViaGetter<double>(busGuard_.get(), *peCustom), 42.5);
    EXPECT_THROW(
        iface->set_property("CustomSet", std::any(std::string("mismatch"))),
        std::bad_any_cast);
}

TEST_F(ObjectServerPropertyTest, CustomSetterReceivesIsolatedValue)
{
    int32_t source = 1;
    auto iface = server_->add_interface(objPath, ifaceName);
    ASSERT_TRUE(iface->register_property(
        "Isolated", int32_t{0}, [&](const int32_t& req, int32_t& prop) {
            source = 2;
            prop = req;
            return true;
        }));
    ASSERT_TRUE(iface->initialize(true));

    const auto* pe = sdbus_.findProp("Isolated");
    ASSERT_NE(pe, nullptr);

    EXPECT_TRUE(iface->set_property("Isolated", source));
    EXPECT_EQ(readViaGetter<int32_t>(busGuard_.get(), *pe), 1);

    std::any boxed = int32_t{5};
    auto iface2 = server_->add_interface(
        "/xyz/openbmc_project/sdbusplus/test/Obj2", ifaceName);
    ASSERT_TRUE(iface2->register_property(
        "IsolatedAny", int32_t{0}, [&](const int32_t& req, int32_t& prop) {
            boxed = int32_t{9};
            prop = req;
            return true;
        }));
    ASSERT_TRUE(iface2->initialize(true));
    const auto* peAny = sdbus_.findProp("IsolatedAny");
    ASSERT_NE(peAny, nullptr);

    EXPECT_TRUE(iface2->set_property("IsolatedAny", boxed));
    EXPECT_EQ(readViaGetter<int32_t>(busGuard_.get(), *peAny), 5);
}

TEST_F(ObjectServerPropertyTest, CustomGetterAndSetterSemantics)
{
    int customSetCalls = 0;
    auto lvalueSetter = [&](const int32_t& req, int32_t& prop) -> bool {
        ++customSetCalls;
        if (req < 0)
        {
            return false;
        }
        if (req > 100)
        {
            return true;
        }
        prop = req;
        return true;
    };

    int customGetCalls = 0;
    auto iface = server_->add_interface(objPath, ifaceName);
    ASSERT_TRUE(
        iface->register_property("CustomSet", int32_t{10}, lvalueSetter));
    ASSERT_TRUE(iface->register_property_r(
        "CustomGet", int32_t{5}, sdbusplus::vtable::property_::emits_change,
        [&](const int32_t& cur) {
            ++customGetCalls;
            return cur + 1;
        }));
    ASSERT_TRUE(iface->register_property_rw(
        "CustomBoth", int32_t{20}, sdbusplus::vtable::property_::emits_change,
        [](const int32_t& req, int32_t& prop) {
            if (req == prop)
            {
                return true;
            }
            if (req < 0)
            {
                return false;
            }
            prop = req;
            return true;
        },
        [](const int32_t& cur) { return cur * 2; }));
    ASSERT_TRUE(iface->initialize(true));

    const auto* peSet = sdbus_.findProp("CustomSet");
    const auto* peGet = sdbus_.findProp("CustomGet");
    const auto* peBoth = sdbus_.findProp("CustomBoth");
    ASSERT_NE(peSet, nullptr);
    ASSERT_NE(peGet, nullptr);
    ASSERT_NE(peBoth, nullptr);

    sdbus_.emitCount = 0;
    EXPECT_FALSE(iface->set_property("CustomSet", int32_t{-1}));
    EXPECT_EQ(sdbus_.emitCount, 0u);
    EXPECT_EQ(readViaGetter<int32_t>(busGuard_.get(), *peSet), 10);

    EXPECT_FALSE(
        (iface->set_property<int32_t, true>("CustomSet", int32_t{200})));
    EXPECT_TRUE(iface->set_property("CustomSet", int32_t{200}));
    EXPECT_EQ(sdbus_.emitCount, 0u);
    EXPECT_EQ(readViaGetter<int32_t>(busGuard_.get(), *peSet), 10);

    EXPECT_TRUE(iface->set_property("CustomSet", int32_t{42}));
    EXPECT_EQ(sdbus_.emitCount, 1u);
    EXPECT_EQ(readViaGetter<int32_t>(busGuard_.get(), *peSet), 42);
    EXPECT_EQ(writeViaSetter<int32_t>(busGuard_.get(), *peSet, 55), 1);
    EXPECT_EQ(sdbus_.emitCount, 2u);
    EXPECT_EQ(readViaGetter<int32_t>(busGuard_.get(), *peSet), 55);
    EXPECT_EQ(customSetCalls, 5);

    EXPECT_EQ(readViaGetter<int32_t>(busGuard_.get(), *peGet), 6);
    EXPECT_EQ(readViaGetter<int32_t>(busGuard_.get(), *peGet), 7);
    EXPECT_EQ(customGetCalls, 2);

    sdbus_.emitCount = 0;
    EXPECT_FALSE(iface->set_property("CustomBoth", int32_t{-5}));
    EXPECT_EQ(sdbus_.emitCount, 0u);
    EXPECT_TRUE(iface->set_property("CustomBoth", int32_t{25}));
    EXPECT_EQ(sdbus_.emitCount, 1u);
    // signal_property() invokes the custom getter once (25 -> 50) and the
    // explicit getter call below invokes it again (50 -> 100), preserving
    // callback_get_instance's store-back behavior.
    EXPECT_EQ(readViaGetter<int32_t>(busGuard_.get(), *peBoth), 100);
    EXPECT_FALSE(
        (iface->set_property<int32_t, true>("CustomBoth", int32_t{100})));
    EXPECT_EQ(sdbus_.emitCount, 1u);
}

TEST_F(ObjectServerPropertyTest, SetPropertyNameInputs)
{
    auto iface = server_->add_interface(objPath, ifaceName);
    ASSERT_TRUE(iface->register_property(
        "StrProp", std::string("init"),
        sdbusplus::asio::PropertyPermission::readWrite));
    ASSERT_TRUE(iface->initialize(true));

    const auto* pe = sdbus_.findProp("StrProp");
    ASSERT_NE(pe, nullptr);

    const char* cstrName = "StrProp";
    const std::string strName = "StrProp";

    EXPECT_TRUE(iface->set_property("StrProp", std::string("literal")));
    EXPECT_EQ(readViaGetter<std::string>(busGuard_.get(), *pe), "literal");
    EXPECT_TRUE(iface->set_property(cstrName, std::string("cstr")));
    EXPECT_EQ(readViaGetter<std::string>(busGuard_.get(), *pe), "cstr");
    EXPECT_TRUE(iface->set_property(strName, std::string("str")));
    EXPECT_EQ(readViaGetter<std::string>(busGuard_.get(), *pe), "str");
    EXPECT_TRUE((iface->set_property<std::string, true>("StrProp", "hello")));
    EXPECT_FALSE((iface->set_property<std::string, true>("StrProp", "hello")));
    EXPECT_EQ(readViaGetter<std::string>(busGuard_.get(), *pe), "hello");

    bool (sdbusplus::asio::dbus_interface::*fnPtr)(const std::string&,
                                                   const std::string&) =
        &sdbusplus::asio::dbus_interface::set_property<std::string>;
    EXPECT_TRUE((iface.get()->*fnPtr)("StrProp", "member-ptr"));
    EXPECT_EQ(readViaGetter<std::string>(busGuard_.get(), *pe), "member-ptr");
}

TEST_F(ObjectServerPropertyTest, DBusSessionPropertiesRoundTrip)
{
    const std::string serviceName = conn_->get_unique_name();
    ASSERT_FALSE(serviceName.empty());

    auto iface = server_->add_interface(objPath, ifaceName);
    ASSERT_TRUE(iface->register_property(
        "Number", +0.0, sdbusplus::asio::PropertyPermission::readWrite));
    ASSERT_TRUE(iface->register_property(
        "Endpoints", makeEndpoints(4, 1),
        sdbusplus::asio::PropertyPermission::readWrite));
    ASSERT_TRUE(iface->initialize(true));

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    std::atomic<bool> done{false};
    std::atomic<bool> clientOk{false};
    std::atomic<int> nanSignals{0};
    std::exception_ptr clientError;

    std::thread client([&] {
        try
        {
            sd_bus* rawClient = nullptr;
            if (sd_bus_open_user(&rawClient) < 0)
            {
                done.store(true, std::memory_order_release);
                return;
            }
            UniqueSdBus clientGuard(rawClient);
            sdbusplus::bus_t clientBus(clientGuard.get(),
                                       &sdbusplus::sdbus_impl);

            auto remainingUsec = [&]() -> uint64_t {
                auto now = std::chrono::steady_clock::now();
                if (now >= deadline)
                {
                    return 1000;
                }
                return static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        deadline - now)
                        .count());
            };

            sdbusplus::bus::match_t propChanged(
                clientBus,
                sdbusplus::bus::match::rules::propertiesChanged(objPath,
                                                                ifaceName),
                [&](sdbusplus::message_t& m) {
                    std::string changedIface;
                    std::vector<std::pair<
                        std::string,
                        std::variant<double, std::vector<std::string>>>>
                        props;
                    m.read(changedIface, props);
                    for (const auto& [k, v] : props)
                    {
                        if (k == "Number")
                        {
                            if (const auto* d = std::get_if<double>(&v);
                                d != nullptr && std::isnan(*d))
                            {
                                nanSignals.fetch_add(1,
                                                     std::memory_order_relaxed);
                            }
                        }
                    }
                });

            auto setProp = [&](const char* name, auto val) {
                auto m = clientBus.new_method_call(
                    serviceName.c_str(), objPath,
                    "org.freedesktop.DBus.Properties", "Set");
                m.append(ifaceName, name, std::variant<decltype(val)>(val));
                (void)clientBus.call(m, remainingUsec());
            };

            auto getDouble = [&](const char* name) {
                auto m = clientBus.new_method_call(
                    serviceName.c_str(), objPath,
                    "org.freedesktop.DBus.Properties", "Get");
                m.append(ifaceName, name);
                auto reply = clientBus.call(m, remainingUsec());
                std::variant<double> out;
                reply.read(out);
                return std::get<double>(out);
            };

            auto getVec = [&](const char* name) {
                auto m = clientBus.new_method_call(
                    serviceName.c_str(), objPath,
                    "org.freedesktop.DBus.Properties", "Get");
                m.append(ifaceName, name);
                auto reply = clientBus.call(m, remainingUsec());
                std::variant<std::vector<std::string>> out;
                reply.read(out);
                return std::get<std::vector<std::string>>(out);
            };

            bool ok = true;
            setProp("Number", -0.0);
            double d = getDouble("Number");
            ok = ok && (d == 0.0) && std::signbit(d);

            setProp("Number", +0.0);
            d = getDouble("Number");
            ok = ok && (d == 0.0) && !std::signbit(d);

            const double nanVal = std::numeric_limits<double>::quiet_NaN();
            setProp("Number", nanVal);
            setProp("Number", nanVal);
            while (nanSignals.load() < 2 &&
                   std::chrono::steady_clock::now() < deadline)
            {
                clientBus.wait(std::chrono::milliseconds(20));
                clientBus.process_discard();
            }
            ok = ok && (nanSignals.load() == 2);

            const auto nextEndpoints = makeEndpoints(4, 9);
            setProp("Endpoints", nextEndpoints);
            ok = ok && (getVec("Endpoints") == nextEndpoints);

            clientOk.store(ok, std::memory_order_release);
        }
        catch (...)
        {
            clientError = std::current_exception();
        }
        done.store(true, std::memory_order_release);
    });

    while (!done.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline)
    {
        io_.run_for(std::chrono::milliseconds(5));
        io_.restart();
    }
    client.join();
    ASSERT_EQ(clientError, nullptr);
    EXPECT_TRUE(done.load());
    EXPECT_TRUE(clientOk.load());
}

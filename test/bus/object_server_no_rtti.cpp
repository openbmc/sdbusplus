#include <systemd/sd-bus.h>

#include <boost/asio/io_context.hpp>
#include <sdbusplus/asio/connection.hpp>
#include <sdbusplus/asio/object_server.hpp>
#include <sdbusplus/bus.hpp>

#include <any>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#if defined(__cpp_rtti)
#error "This test must be compiled with -fno-rtti"
#endif

namespace
{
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
} // namespace

TEST(ObjectServerNoRttiTest, SetPropertyAndTypeMismatchWithoutRtti)
{
    sd_bus* rawBus = nullptr;
    ASSERT_GE(sd_bus_open_user(&rawBus), 0);
    UniqueSdBus busGuard(rawBus);

    boost::asio::io_context io;
    auto conn = std::make_shared<sdbusplus::asio::connection>(
        io, sdbusplus::bus_t(busGuard.get(), &sdbusplus::sdbus_impl));
    sdbusplus::asio::object_server server(conn, true);
    auto iface =
        server.add_interface("/xyz/openbmc_project/sdbusplus/test/NoRtti",
                             "xyz.openbmc_project.sdbusplus.test.NoRtti");
    ASSERT_TRUE(iface->register_property(
        "Value", +0.0, sdbusplus::asio::PropertyPermission::readWrite));
    ASSERT_TRUE(iface->register_property(
        "Endpoints", std::vector<std::string>{"/a"},
        sdbusplus::asio::PropertyPermission::readWrite));
    ASSERT_TRUE(iface->register_property(
        "Var", std::variant<std::string, double>{+0.0},
        sdbusplus::asio::PropertyPermission::readWrite));
    ASSERT_TRUE(iface->initialize(true));

    EXPECT_TRUE(iface->set_property("Value", -0.0));
    EXPECT_FALSE((iface->set_property<double, true>("Value", +0.0)));
    EXPECT_TRUE((iface->set_property<double, true>(
        "Value", std::numeric_limits<double>::quiet_NaN())));
    EXPECT_TRUE(iface->set_property("Value", std::any(42.5)));
    EXPECT_THROW(iface->set_property("Value", int32_t{7}), std::bad_any_cast);
    EXPECT_THROW(iface->set_property("Value", std::any(int32_t{7})),
                 std::bad_any_cast);
    EXPECT_FALSE((iface->set_property<std::vector<std::string>, true>(
        "Endpoints", std::vector<std::string>{"/a"})));
    EXPECT_TRUE(
        iface->set_property("Endpoints", std::vector<std::string>{"/b"}));
    EXPECT_FALSE((iface->set_property<std::variant<std::string, double>, true>(
        "Var", -0.0)));
}

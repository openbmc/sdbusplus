// Contract test: generated enums satisfy BOTH the public
// `has_convert_*_string_v` predicates (via the explicit marker) and pure
// unqualified-ADL `to_string` probes. Downstream generic code
// shaped like phosphor-logging's lg2 layer must therefore exclude sdbusplus
// enums from its generic overload:
//
//   log_convert(h, f, V v)    requires sdbusplus_enum<V>
//   log_convert(h, f, V&& v)  requires has_to_string<V> && !sdbusplus_enum<V>
//
// Without the exclusion the pair is ambiguous. This test locks in this
// side: the ADL customization points exist, and resolution against the
// hardened shape selects the sdbusplus wire format.

#include <server/Test/server.hpp>

#include <string>

#include <gtest/gtest.h>

using TestIf = sdbusplus::server::server::Test;

namespace adl_compat
{

// Mirror of phosphor-logging's `sdbusplus_enum` (public predicate).
template <typename T>
concept sdbusplus_enum = sdbusplus::message::has_convert_from_string_v<T>;

// Mirror of phosphor-logging's `has_to_string`: a pure ADL probe.
// Ordinary unqualified lookup from this namespace finds no `to_string`,
// so this is true only if argument-dependent lookup finds one in the
// argument's own namespaces.
template <typename T>
concept adl_to_string = requires(T&& t) { to_string(t); };

// Mirror of the by-value sdbusplus-enum overload.
template <sdbusplus_enum V>
constexpr int log_convert(const char*, V)
{
    return 1;
}

// Mirror of the forwarding-ref generic `to_string` overload, WITH the
// downstream exclusion that keeps the pair unambiguous.
template <adl_to_string V>
    requires(!sdbusplus_enum<V>)
constexpr int log_convert(const char*, V&&)
{
    return 2;
}

} // namespace adl_compat

// The public-predicate side of the contract.
static_assert(sdbusplus::message::has_convert_from_string_v<TestIf::EnumOne>);
static_assert(sdbusplus::message::has_convert_to_string_v<TestIf::EnumOne>);
static_assert(sdbusplus::message::has_convert_from_string_v<TestIf::EnumTwo>);

// The explicit opt-in side of the contract: generated enums carry the
// marker, which is what the message codec dispatches on (not the mere
// existence of an ADL `to_string`).
static_assert(
    sdbusplus::message::details::is_sdbusplus_enum_v<TestIf::EnumOne>);
static_assert(
    sdbusplus::message::details::is_sdbusplus_enum_v<TestIf::EnumTwo>);
// A downstream-style pure ADL probe still sees the generated functions.
static_assert(adl_compat::adl_to_string<TestIf::EnumOne>,
              "generated sdbusplus enums must provide ADL to_string");
static_assert(adl_compat::adl_to_string<TestIf::EnumTwo>,
              "generated sdbusplus enums must provide ADL to_string");

// The wire values produced through every layer must agree.
TEST(EnumAdlCompat, AllLayersAgreeOnWireValue)
{
    EXPECT_EQ("server.Test.EnumOne.OneA",
              sdbusplus::message::convert_to_string(TestIf::EnumOne::OneA));
    EXPECT_EQ("server.Test.EnumOne.OneA",
              TestIf::convertEnumOneToString(TestIf::EnumOne::OneA));
    EXPECT_EQ("server.Test.EnumOne.OneA",
              sdbusplus::common::server::to_string(TestIf::EnumOne::OneA));
}

// End-to-end: overload resolution against the hardened downstream shape must
// be unambiguous and select the trait-based (by-value) overload, for both
// rvalues and lvalues.
static_assert(adl_compat::log_convert("h", TestIf::EnumOne::OneA) == 1);
static_assert(adl_compat::log_convert("h", TestIf::EnumTwo::TwoB) == 1);

TEST(EnumAdlCompat, SdbusplusOverloadSelectedForRvalue)
{
    EXPECT_EQ(1, adl_compat::log_convert("h", TestIf::EnumOne::OneA));
    EXPECT_EQ(1, adl_compat::log_convert("h", TestIf::EnumTwo::TwoB));
}

TEST(EnumAdlCompat, SdbusplusOverloadSelectedForLvalue)
{
    // Downstream passes named objects (e.g. `Method&`), so cover lvalues.
    TestIf::EnumOne e1 = TestIf::EnumOne::OneB;
    TestIf::EnumTwo e2 = TestIf::EnumTwo::TwoA;
    EXPECT_EQ(1, adl_compat::log_convert("h", e1));
    EXPECT_EQ(1, adl_compat::log_convert("h", e2));
}

TEST(EnumAdlCompat, AdlRoundTrip)
{
    using E = TestIf::EnumOne;
    EXPECT_EQ("server.Test.EnumOne.OneA", to_string(E::OneA));
    auto o = from_string("server.Test.EnumOne.OneB", std::type_identity<E>{});
    ASSERT_TRUE(o.has_value());
    EXPECT_EQ(E::OneB, *o);
    EXPECT_FALSE(from_string("nope", std::type_identity<E>{}).has_value());
}

// A foreign type with its own ADL `to_string` but no sdbusplus opt-in
// (`is_sdbusplus_enum_v` marker). The message codec must ignore its
// `to_string`; downstream generic handling still applies to it.
namespace foreign
{
enum class Widget
{
    A,
    B
};
inline std::string to_string(Widget w)
{
    return w == Widget::A ? "a" : "b";
}
} // namespace foreign

// The explicit opt-in is missing, so the message codec rejects the foreign
// type even though an ADL `to_string` exists for it.
static_assert(
    !sdbusplus::message::details::is_sdbusplus_enum_v<foreign::Widget>);
static_assert(!sdbusplus::message::has_convert_to_string_v<foreign::Widget>);
static_assert(!sdbusplus::message::has_convert_from_string_v<foreign::Widget>);

TEST(EnumAdlCompat, ForeignToStringIgnoredByCodec)
{
    // Unqualified lookup still finds the foreign `to_string` for
    // hand-written code; it just isn't a message-codec customization point.
    EXPECT_EQ("a", to_string(foreign::Widget::A));
    // And the downstream generic overload (which excludes only sdbusplus
    // enums) still applies to it.
    EXPECT_EQ(2, adl_compat::log_convert("h", foreign::Widget::B));
}

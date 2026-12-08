#include <unistd.h>

#include <sdbusplus/varlink/codec.hpp>
#include <sdbusplus/varlink/protocol.hpp>
#include <server/Test/common.hpp>

#include <cmath>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

namespace varlink = sdbusplus::varlink;
using EnumOne = sdbusplus::common::server::Test::EnumOne;

template <typename T>
void roundTrip(const T& value, const char* expected)
{
    varlink::encode_context ectx{};
    auto j = varlink::encode(value, ectx);
    EXPECT_EQ(j.dump(), expected);

    varlink::decode_context dctx{ectx.get()};
    EXPECT_EQ(varlink::decode<T>(j, dctx), value);
}

TEST(VarlinkCodec, Basic)
{
    roundTrip(true, "true");
    roundTrip(uint8_t{200}, "200");
    roundTrip(int64_t{-5}, "-5");
    roundTrip(uint64_t{18446744073709551615ULL}, "18446744073709551615");
    roundTrip(std::string("hi"), "\"hi\"");
    roundTrip(sdbusplus::object_path("/a/b"), "\"/a/b\"");
    roundTrip(1.5, "1.5");
}

TEST(VarlinkCodec, Enum)
{
    // Enumerations use the bare value name.
    roundTrip(EnumOne::OneB, "\"OneB\"");

    varlink::decode_context ctx{};
    EXPECT_THROW(varlink::decode<EnumOne>(nlohmann::json("Bogus"), ctx),
                 varlink::decode_error);
    EXPECT_THROW(varlink::decode<EnumOne>(
                     nlohmann::json("server.Test.EnumOne.OneA"), ctx),
                 varlink::decode_error);
}

TEST(VarlinkCodec, NonFiniteDouble)
{
    varlink::encode_context ectx{};
    EXPECT_TRUE(varlink::encode(std::nan(""), ectx).is_null());
    EXPECT_TRUE(varlink::encode(std::numeric_limits<double>::infinity(), ectx)
                    .is_null());

    varlink::decode_context dctx{};
    EXPECT_TRUE(std::isnan(varlink::decode<double>(nullptr, dctx)));
    EXPECT_TRUE(std::isnan(varlink::decode_field<double>(
        nlohmann::json::object(), "Missing", dctx)));
}

TEST(VarlinkCodec, Containers)
{
    roundTrip(std::set<int32_t>{3, 1}, "[1,3]");
    // Nested containers are wrapped in {"value": ...}.
    roundTrip(std::vector<std::vector<int32_t>>{{1, 2}, {3}},
              "[{\"value\":[1,2]},{\"value\":[3]}]");
    roundTrip(std::map<std::string, std::vector<std::string>>{{"k", {"v"}}},
              "{\"k\":{\"value\":[\"v\"]}}");
    // String-like, integer and enum keys become object members.
    roundTrip(std::map<EnumOne, int32_t>{{EnumOne::OneA, 1}}, "{\"OneA\":1}");
    roundTrip(std::map<int32_t, int32_t>{{-3, 1}}, "{\"-3\":1}");
    // Other keys become an array of {key, value}.
    roundTrip(std::map<std::tuple<int32_t, int32_t>, int32_t>{{{1, 2}, 3}},
              "[{\"key\":{\"f0\":1,\"f1\":2},\"value\":3}]");
}

TEST(VarlinkCodec, StructAndVariant)
{
    roundTrip(std::tuple<std::string, EnumOne, double>{"a", EnumOne::OneA, 1.5},
              "{\"f0\":\"a\",\"f1\":\"OneA\",\"f2\":1.5}");

    using V = std::variant<EnumOne, std::string>;
    roundTrip(V{std::string("C")}, "{\"s\":\"C\"}");
    // Both alternatives have signature 's'; the first which decodes wins.
    roundTrip(V{EnumOne::OneB}, "{\"s\":\"OneB\"}");
    roundTrip(
        std::variant<int64_t, std::vector<uint8_t>>{std::vector<uint8_t>{1}},
        "{\"ay\":[1]}");

    varlink::decode_context ctx{};
    EXPECT_THROW(varlink::decode<V>(nlohmann::json{{"x", 1}}, ctx),
                 varlink::decode_error);
}

TEST(VarlinkCodec, Range)
{
    varlink::decode_context ctx{};
    EXPECT_THROW(varlink::decode<uint8_t>(nlohmann::json(300), ctx),
                 varlink::decode_error);
    EXPECT_THROW(varlink::decode<uint32_t>(nlohmann::json(-1), ctx),
                 varlink::decode_error);
    EXPECT_THROW(varlink::decode<int32_t>(nlohmann::json(1.5), ctx),
                 varlink::decode_error);
    EXPECT_THROW(varlink::decode<std::string>(nlohmann::json(1), ctx),
                 varlink::decode_error);
}

TEST(VarlinkCodec, Fields)
{
    varlink::decode_context ctx{};
    auto params = nlohmann::json{{"A", 1}, {"B", "x"}};

    EXPECT_EQ(varlink::decode_field<int32_t>(params, "A", ctx), 1);
    EXPECT_THROW(varlink::decode_field<int32_t>(params, "B", ctx),
                 varlink::invalid_parameter);
    try
    {
        varlink::decode_field<int32_t>(params, "C", ctx);
        FAIL();
    }
    catch (const varlink::invalid_parameter& e)
    {
        EXPECT_EQ(e.parameter(), "C");
    }
    EXPECT_FALSE(varlink::decode_optional_field<int32_t>(params, "C", ctx));
    EXPECT_EQ(varlink::decode_optional_field<int32_t>(params, "A", ctx), 1);
}

TEST(VarlinkCodec, UnixFd)
{
    varlink::encode_context ectx{};
    auto j = varlink::encode(sdbusplus::message::unix_fd{STDIN_FILENO}, ectx);
    EXPECT_EQ(j, 0);
    ASSERT_EQ(ectx.get().size(), 1u);
    // The encoder sends a duplicate.
    EXPECT_NE(ectx.get()[0], STDIN_FILENO);

    varlink::decode_context dctx{{42}};
    EXPECT_EQ(varlink::decode<sdbusplus::message::unix_fd>(0, dctx).fd, 42);
    EXPECT_THROW(varlink::decode<sdbusplus::message::unix_fd>(1, dctx),
                 varlink::decode_error);
}

TEST(VarlinkProtocol, ParseCall)
{
    auto c = varlink::call::parse(
        {{"method", "a.b.Method"}, {"parameters", {{"x", 1}}}, {"more", true}});
    EXPECT_EQ(c.interface(), "a.b");
    EXPECT_EQ(c.member(), "Method");
    EXPECT_TRUE(c.more);
    EXPECT_FALSE(c.oneway);
    EXPECT_EQ(c.parameters["x"], 1);

    EXPECT_THROW(varlink::call::parse({{"parameters", {}}}), varlink::error);
    EXPECT_THROW(varlink::call::parse({{"method", "a.b.C"}, {"more", 1}}),
                 varlink::error);
}

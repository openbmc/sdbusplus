#include <sdbusplus/message/types.hpp>
#include <sdbusplus/utility/tuple_to_array.hpp>

#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include <gtest/gtest.h>

template <typename... Args>
auto dbus_string(Args&&... /*args*/)
{
    return std::string(sdbusplus::utility::tuple_to_array(
                           sdbusplus::message::types::type_id<Args...>())
                           .data());
}

TEST(MessageTypes, Integer)
{
    EXPECT_EQ(dbus_string(1), "i");
}

TEST(MessageTypes, Double)
{
    EXPECT_EQ(dbus_string(1.0), "d");
}

TEST(MessageTypes, MultipleParameter)
{
    EXPECT_EQ(dbus_string(false, true), "bb");
    EXPECT_EQ(dbus_string(1, 2, 3, true, 1.0), "iiibd");
}

TEST(MessageTypes, StringReferences)
{
    std::string a = "a";
    std::string b = "b";
    const char* c = "c";

    EXPECT_EQ(dbus_string(a, std::move(b), c), "sss");
}

TEST(MessageTypes, ObjectPath)
{
    EXPECT_EQ(dbus_string(sdbusplus::object_path("/asdf")), "o");
}

TEST(MessageTypes, ObjectPathFilename)
{
    EXPECT_EQ(sdbusplus::object_path("/abc/def").filename(), "def");
    EXPECT_EQ(sdbusplus::object_path("/abc/").filename(), "");
    EXPECT_EQ(sdbusplus::object_path("/abc").filename(), "abc");
    EXPECT_EQ(sdbusplus::object_path("/_61bc").filename(), "abc");
    EXPECT_EQ(sdbusplus::object_path("/").filename(), "");
    EXPECT_EQ(sdbusplus::object_path("").filename(), "");
    EXPECT_EQ(sdbusplus::object_path("abc").filename(), "");
    EXPECT_EQ(sdbusplus::object_path("/_2d").filename(), "-");
    EXPECT_EQ(sdbusplus::object_path("/_20").filename(), " ");
    EXPECT_EQ(sdbusplus::object_path("/_2F").filename(), "/");
    EXPECT_EQ(sdbusplus::object_path("/_").filename(), "");
    EXPECT_EQ(sdbusplus::object_path("/_2").filename(), "");
    EXPECT_EQ(sdbusplus::object_path("/_2y").filename(), "");
    EXPECT_EQ(sdbusplus::object_path("/_y2").filename(), "");
    EXPECT_EQ(sdbusplus::object_path("/bios_active").filename(), "bios_active");
}

TEST(MessageTypes, ObjectPathParent)
{
    EXPECT_EQ(sdbusplus::object_path("/abc/def").parent_path(),
              sdbusplus::object_path("/abc"));
    EXPECT_EQ(sdbusplus::object_path("/abc/").parent_path(),
              sdbusplus::object_path("/abc"));
    EXPECT_EQ(sdbusplus::object_path("/abc").parent_path(),
              sdbusplus::object_path("/"));
    EXPECT_EQ(sdbusplus::object_path("/").parent_path(),
              sdbusplus::object_path("/"));
}

TEST(MessageTypes, ObjectPathOperatorSlash)
{
    // append empty string
    EXPECT_THROW(sdbusplus::object_path("/") / "", std::invalid_argument);
    EXPECT_THROW(sdbusplus::object_path("/abc") / "", std::invalid_argument);

    EXPECT_EQ(sdbusplus::object_path("/") / "abc",
              sdbusplus::object_path("/abc"));
    EXPECT_EQ(sdbusplus::object_path("/") / "abc",
              sdbusplus::object_path("/abc"));
    EXPECT_EQ(sdbusplus::object_path("/abc") / "def",
              sdbusplus::object_path("/abc/def"));
    EXPECT_EQ(sdbusplus::object_path("/abc") / "-",
              sdbusplus::object_path("/abc/_2d"));
    EXPECT_EQ(sdbusplus::object_path("/abc") / " ",
              sdbusplus::object_path("/abc/_20"));
    EXPECT_EQ(sdbusplus::object_path("/abc") / "/",
              sdbusplus::object_path("/abc/_2f"));
    EXPECT_EQ(sdbusplus::object_path("/abc") / "ab_cd",
              sdbusplus::object_path("/abc/ab_cd"));
    EXPECT_EQ(sdbusplus::object_path("/abc") / "_ab_cd",
              sdbusplus::object_path("/abc/_5fab_5fcd"));
    EXPECT_EQ(sdbusplus::object_path("/abc") / "ab-c_d",
              sdbusplus::object_path("/abc/_61b_2dc_5fd"));

    // Test the std::string overload.  This is largely just for coverage
    EXPECT_EQ(sdbusplus::object_path("/") / std::string("abc"),
              sdbusplus::object_path("/abc"));
}

TEST(MessageTypes, ObjectPathOperatorSlashEqual)
{
    sdbusplus::object_path path("/");
    path /= "abc";
    EXPECT_EQ(path, sdbusplus::object_path("/abc"));

    sdbusplus::object_path path2("/");
    path2 /= std::string("d-ef");
    EXPECT_EQ(path2, sdbusplus::object_path("/_64_2def"));

    sdbusplus::object_path path3("/xyz");
    EXPECT_THROW(path3 /= "", std::invalid_argument);

    try
    {
        path3 /= "";
    }
    catch (const std::invalid_argument& e)
    {
        // The exception should contain the path we were trying to append to
        auto s = std::string(e.what());
        EXPECT_TRUE(s.contains(path3.string()));
    }
}

TEST(MessageTypes, ObjectPathConstructors)
{
    // std::string and string_view convert implicitly; const char* stays
    // explicit so std::variant<std::string, object_path> stays
    // unambiguous for literals (bmcweb CI failure with implicit cstr:
    // literal -> string vs literal -> object_path are equally good).
    // A literal still needs two user conversions to reach object_path
    // via string/view, so it is not implicitly convertible -- same as
    // before this change.
    std::string s = "/abc";
    std::string_view v = "/abc";
    const char* p = "/abc";

    EXPECT_EQ(sdbusplus::object_path(s).str, "/abc");
    EXPECT_EQ(sdbusplus::object_path(std::string("/abc")).str, "/abc");
    EXPECT_EQ(sdbusplus::object_path(v).str, "/abc");
    EXPECT_EQ(sdbusplus::object_path(p).str, "/abc");
    EXPECT_EQ(sdbusplus::object_path("/abc").str, "/abc");
    EXPECT_EQ(sdbusplus::object_path(std::string_view("/abc")).str, "/abc");

    // Non-NUL-terminated view must copy only [data, data + size).
    char buf[6] = {'/', 'a', 'b', 'c', 'X', 'Y'};
    std::string_view nv(buf, 4);
    sdbusplus::object_path from_view(nv);
    EXPECT_EQ(from_view.str, "/abc");
    EXPECT_EQ(from_view.str.size(), 4u);
    EXPECT_EQ(from_view.str.c_str()[4], '\0');

    // string_view is implicit, const char* is explicit.
    static_assert(
        std::is_convertible_v<std::string_view, sdbusplus::object_path>);
    static_assert(!std::is_convertible_v<const char*, sdbusplus::object_path>);
    static_assert(
        std::is_constructible_v<sdbusplus::object_path, std::string_view>);
    static_assert(std::is_constructible_v<sdbusplus::object_path, const char*>);

    // Implicit conversion works for std::string and string_view sources.
    auto takes_path = [](const sdbusplus::object_path& o) { return o.str; };
    EXPECT_EQ(takes_path(s), "/abc");
    EXPECT_EQ(takes_path(std::string("/abc")), "/abc");
    EXPECT_EQ(takes_path(v), "/abc");
    // const char* / literals need explicit construction (as before).
    EXPECT_EQ(takes_path(sdbusplus::object_path(p)), "/abc");
    EXPECT_EQ(takes_path(sdbusplus::object_path("/abc")), "/abc");

    sdbusplus::object_path copy_init = s;
    EXPECT_EQ(copy_init.str, "/abc");
    sdbusplus::object_path copy_view = v;
    EXPECT_EQ(copy_view.str, "/abc");

    // Variant regression: literals must select std::string, not be ambiguous.
    std::variant<std::string, sdbusplus::object_path> vs = "/lit";
    EXPECT_TRUE(std::holds_alternative<std::string>(vs));
    std::variant<sdbusplus::object_path, std::string> vs2 = "/lit";
    EXPECT_TRUE(std::holds_alternative<std::string>(vs2));
}

TEST(MessageTypes, ObjectPathComparisons)
{
    // Literals must not be ambiguous now that const char* is a ctor source.
    // This regressed test/message/native_types.cpp ASSERT_EQ(p, "/asdf/").
    sdbusplus::object_path p("/abc");
    std::string s = "/abc";
    std::string_view v = "/abc";
    const char* c = "/abc";

    EXPECT_TRUE(p == s);
    EXPECT_TRUE(p == v);
    EXPECT_TRUE(p == c);
    EXPECT_TRUE(p == "/abc");
    EXPECT_TRUE(s == p);
    EXPECT_TRUE(v == p);
    EXPECT_TRUE(c == p);
    EXPECT_TRUE("/abc" == p);

    EXPECT_FALSE(p != s);
    EXPECT_FALSE(p != v);
    EXPECT_FALSE(p != c);
    EXPECT_FALSE(p != "/abc");

    EXPECT_TRUE(p == sdbusplus::object_path("/abc"));
    EXPECT_LT(sdbusplus::object_path("/a"), sdbusplus::object_path("/b"));
    EXPECT_LT(sdbusplus::object_path("/a"), std::string("/b"));
    EXPECT_LT(sdbusplus::object_path("/a"), std::string_view("/b"));
    EXPECT_LT(sdbusplus::object_path("/a"), "/b");
    EXPECT_LT(std::string("/a"), p);
    EXPECT_LT(std::string_view("/a"), p);
    EXPECT_LT("/a", p);
}

TEST(MessageTypes, Signature)
{
    EXPECT_EQ(dbus_string(sdbusplus::message::signature("sss")), "g");
}

TEST(MessageTypes, VectorOfString)
{
    std::vector<std::string> s = {"a", "b"};

    EXPECT_EQ(dbus_string(s), "as");
}

TEST(MessageTypes, SetOfString)
{
    std::set<std::string> s = {"a", "b"};

    EXPECT_EQ(dbus_string(s), "as");
}

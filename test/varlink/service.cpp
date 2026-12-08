#include <unistd.h>

#include <sdbusplus/async.hpp>
#include <sdbusplus/varlink/client.hpp>
#include <sdbusplus/varlink/service.hpp>
#include <server/Test/varlink.hpp>
#include <server/TestWithMethod/varlink.hpp>

#include <cmath>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace varlink = sdbusplus::varlink;
using TestEnum = sdbusplus::common::server::Test::EnumOne;
using MethodEnum = sdbusplus::common::server::TestWithMethod::EnumOne;

struct TestObj :
    sdbusplus::async::server_t<TestObj, sdbusplus::aserver::server::Test>
{
    using sdbusplus::async::server_t<
        TestObj, sdbusplus::aserver::server::Test>::server_t;
};

struct MethodObj :
    sdbusplus::async::server_t<MethodObj,
                               sdbusplus::aserver::server::TestWithMethod>
{
    using sdbusplus::async::server_t<
        MethodObj, sdbusplus::aserver::server::TestWithMethod>::server_t;

    auto method_call(update_value_t, MethodEnum value)
        -> sdbusplus::async::task<bool>
    {
        last = value;
        co_return value == MethodEnum::OneB;
    }

    std::optional<MethodEnum> last{};
};

class VarlinkService : public ::testing::Test
{
  public:
    static constexpr auto testPath = "/xyz/openbmc_project/sdbusplus/test";

    std::string socket = "@sdbusplus-varlink-test-" + std::to_string(getpid());
    sdbusplus::async::context ctx;
    varlink::service svc{ctx, socket, {.product = "sdbusplus-test"}};
    TestObj test{ctx, testPath};
    MethodObj method{ctx, testPath};
    sdbusplus::varlink::aserver::server::Test<TestObj> vtest{
        svc, test, testPath};
    sdbusplus::varlink::aserver::server::TestWithMethod<MethodObj> vmethod{
        svc, method, testPath};

    // Run a test body, then stop the context.
    void run(sdbusplus::async::task<> body)
    {
        ctx.spawn(svc.run());
        ctx.spawn(
            [](sdbusplus::async::context& ctx,
               sdbusplus::async::task<> body) -> sdbusplus::async::task<> {
                co_await std::move(body);
                ctx.request_stop();
            }(ctx, std::move(body)));
        ctx.run();
    }
};

TEST_F(VarlinkService, Introspection)
{
    run([](VarlinkService& self) -> sdbusplus::async::task<> {
        varlink::client_connection conn{self.ctx, self.socket};

        auto info = co_await conn.get_info();
        EXPECT_EQ(info["product"], "sdbusplus-test");
        EXPECT_EQ(info["interfaces"],
                  nlohmann::json({"org.varlink.service", "server.test",
                                  "server.testwithmethod"}));

        auto desc = co_await conn.get_interface_description("server.test");
        EXPECT_EQ(desc, sdbusplus::varlink::common::server::Test::description);

        try
        {
            co_await conn.get_interface_description("no.such");
            ADD_FAILURE();
        }
        catch (const varlink::error& e)
        {
            EXPECT_EQ(e.name(), "org.varlink.service.InterfaceNotFound");
        }

        sdbusplus::varlink::client::server::Test c{conn};
        auto paths = co_await c.list_objects();
        EXPECT_EQ(paths, std::vector<std::string>{testPath});
    }(*this));
}

TEST_F(VarlinkService, Properties)
{
    test.some_value(42);

    run([](VarlinkService& self) -> sdbusplus::async::task<> {
        varlink::client_connection conn{self.ctx, self.socket};
        sdbusplus::varlink::client::server::Test c{conn, testPath};

        auto p = co_await c.properties();
        EXPECT_EQ(p.some_value, 42);
        // Non-finite doubles are sent as null, which decodes as NaN.
        EXPECT_TRUE(std::isnan(p.double_as_nan));
        EXPECT_TRUE(std::isnan(p.double_as_inf));

        co_await c.some_value(7);
        EXPECT_EQ(self.test.some_value(), 7);

        // Read-only properties are not parameters of SetProperties, so they
        // are ignored.
        co_await conn.call("server.test.SetProperties", {{"ReadonlyValue", 1}});
        EXPECT_EQ(self.test.readonly_value(), 0);

        // An invalid value rejects the whole request.
        try
        {
            co_await conn.call("server.test.SetProperties",
                               {{"SomeValue", 1}, {"Countable", "bad"}});
            ADD_FAILURE();
        }
        catch (const varlink::error& e)
        {
            EXPECT_EQ(e.name(), "org.varlink.service.InvalidParameter");
            EXPECT_EQ(e.parameters()["parameter"], "Countable");
        }
        EXPECT_EQ(self.test.some_value(), 7);

        try
        {
            co_await conn.call("server.test.GetProperties",
                               {{"object_path", "/no/such"}});
            ADD_FAILURE();
        }
        catch (const varlink::error& e)
        {
            EXPECT_EQ(e.name(), "server.test.NoSuchObject");
        }
    }(*this));
}

TEST_F(VarlinkService, Method)
{
    run([](VarlinkService& self) -> sdbusplus::async::task<> {
        varlink::client_connection conn{self.ctx, self.socket};
        sdbusplus::varlink::client::server::TestWithMethod c{conn};

        EXPECT_TRUE(co_await c.update_value(MethodEnum::OneB));
        EXPECT_EQ(self.method.last, MethodEnum::OneB);
        EXPECT_FALSE(co_await c.update_value(MethodEnum::OneA));

        try
        {
            co_await conn.call("server.testwithmethod.UpdateValue",
                               nlohmann::json::object());
            ADD_FAILURE();
        }
        catch (const varlink::error& e)
        {
            EXPECT_EQ(e.name(), "org.varlink.service.InvalidParameter");
            EXPECT_EQ(e.parameters()["parameter"], "updatedValue");
        }
    }(*this));
}

TEST_F(VarlinkService, WatchProperties)
{
    run([](VarlinkService& self) -> sdbusplus::async::task<> {
        varlink::client_connection conn{self.ctx, self.socket};
        sdbusplus::varlink::client::server::Test c{conn};

        int updates = 0;
        co_await c.watch_properties(
            [&](auto p, std::vector<std::string> changed) {
                ++updates;
                if (updates == 1)
                {
                    // The first reply contains every property.
                    EXPECT_GT(changed.size(), 1u);
                    self.test.some_value(99);
                    return true;
                }
                EXPECT_EQ(changed, std::vector<std::string>{"SomeValue"});
                EXPECT_EQ(p.some_value, 99);
                return false;
            });
        EXPECT_EQ(updates, 2);
    }(*this));
}

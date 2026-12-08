#pragma once

#include <nlohmann/json.hpp>

#include <exception>
#include <string>
#include <string_view>
#include <utility>

/** Varlink protocol primitives (see https://varlink.org/Method-Call).
 *
 *  Messages are JSON objects terminated by a NUL byte.  A call is
 *    {"method": "iface.Method", "parameters": {...},
 *     "oneway": bool, "more": bool, "upgrade": bool}
 *  and a reply is either
 *    {"parameters": {...}, "continues": bool}
 *  or
 *    {"error": "iface.Error", "parameters": {...}}.
 */
namespace sdbusplus::varlink
{

/** A Varlink error.
 *
 *  Thrown by method implementations to reply with an error, and thrown by
 *  clients when an error reply is received.
 */
class error : public std::exception
{
  public:
    explicit error(std::string name,
                   nlohmann::json parameters = nlohmann::json::object()) :
        name_(std::move(name)), parameters_(std::move(parameters)),
        what_(name_ + ": " + parameters_.dump())
    {}

    const std::string& name() const noexcept
    {
        return name_;
    }
    const nlohmann::json& parameters() const noexcept
    {
        return parameters_;
    }
    const char* what() const noexcept override
    {
        return what_.c_str();
    }

  private:
    std::string name_;
    nlohmann::json parameters_;
    std::string what_;
};

/** The standard errors of the org.varlink.service interface. */
namespace service_error
{
inline error interface_not_found(std::string_view interface)
{
    return error("org.varlink.service.InterfaceNotFound",
                 {{"interface", interface}});
}
inline error method_not_found(std::string_view method)
{
    return error("org.varlink.service.MethodNotFound", {{"method", method}});
}
inline error method_not_implemented(std::string_view method)
{
    return error("org.varlink.service.MethodNotImplemented",
                 {{"method", method}});
}
inline error invalid_parameter(std::string_view parameter)
{
    return error("org.varlink.service.InvalidParameter",
                 {{"parameter", parameter}});
}
inline error permission_denied()
{
    return error("org.varlink.service.PermissionDenied");
}
inline error expected_more()
{
    return error("org.varlink.service.ExpectedMore");
}
} // namespace service_error

/** An incoming method call. */
struct call
{
    std::string method;
    nlohmann::json parameters = nlohmann::json::object();
    bool oneway = false;
    bool more = false;
    bool upgrade = false;

    /** The interface portion of the method name. */
    std::string_view interface() const noexcept
    {
        auto pos = method.rfind('.');
        return pos == std::string::npos
                   ? std::string_view{}
                   : std::string_view(method).substr(0, pos);
    }

    /** The member portion of the method name. */
    std::string_view member() const noexcept
    {
        auto pos = method.rfind('.');
        return pos == std::string::npos
                   ? std::string_view(method)
                   : std::string_view(method).substr(pos + 1);
    }

    /** Parse a call from a received message.
     *
     *  @throws error (InvalidParameter) on a malformed call.
     */
    static call parse(const nlohmann::json& j)
    {
        if (!j.is_object())
        {
            throw service_error::invalid_parameter("method");
        }
        call c{};
        auto m = j.find("method");
        if (m == j.end() || !m->is_string())
        {
            throw service_error::invalid_parameter("method");
        }
        c.method = m->get<std::string>();

        if (auto p = j.find("parameters"); p != j.end() && !p->is_null())
        {
            if (!p->is_object())
            {
                throw service_error::invalid_parameter("parameters");
            }
            c.parameters = *p;
        }

        auto flag = [&](const char* name) {
            auto f = j.find(name);
            if (f == j.end() || f->is_null())
            {
                return false;
            }
            if (!f->is_boolean())
            {
                throw service_error::invalid_parameter(name);
            }
            return f->get<bool>();
        };
        c.oneway = flag("oneway");
        c.more = flag("more");
        c.upgrade = flag("upgrade");

        return c;
    }

    nlohmann::json to_json() const
    {
        nlohmann::json j{{"method", method}, {"parameters", parameters}};
        if (oneway)
        {
            j["oneway"] = true;
        }
        if (more)
        {
            j["more"] = true;
        }
        if (upgrade)
        {
            j["upgrade"] = true;
        }
        return j;
    }
};

/** Create a reply message. */
inline nlohmann::json make_reply(nlohmann::json parameters,
                                 bool continues = false)
{
    nlohmann::json j{{"parameters", std::move(parameters)}};
    if (continues)
    {
        j["continues"] = true;
    }
    return j;
}

/** Create an error reply message. */
inline nlohmann::json make_error(const error& e)
{
    return {{"error", e.name()}, {"parameters", e.parameters()}};
}

/** The description of the org.varlink.service interface. */
inline constexpr std::string_view service_interface_description =
    R"(# The Varlink Service Interface is provided by every varlink service. It
# describes the service and the interfaces it implements.
interface org.varlink.service

# Get a list of all the interfaces a service provides and information
# about the implementation.
method GetInfo() -> (
  vendor: string,
  product: string,
  version: string,
  url: string,
  interfaces: []string
)

# Get the description of an interface that is implemented by this service.
method GetInterfaceDescription(interface: string) -> (description: string)

# The requested interface was not found.
error InterfaceNotFound (interface: string)

# The requested method was not found
error MethodNotFound (method: string)

# The interface defines the requested method, but the service does not
# implement it.
error MethodNotImplemented (method: string)

# One of the passed parameters is invalid.
error InvalidParameter (parameter: string)

# Client is denied access
error PermissionDenied ()

# Method is expected to be called with 'more' set to true, but wasn't
error ExpectedMore ()
)";

} // namespace sdbusplus::varlink

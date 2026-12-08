#pragma once

#include <fcntl.h>
#include <unistd.h>

#include <nlohmann/json.hpp>
#include <sdbusplus/message/native_types.hpp>
#include <sdbusplus/message/types.hpp>
#include <sdbusplus/utility/tuple_to_array.hpp>

#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

/** JSON encoding of sdbusplus (D-Bus) types for Varlink.
 *
 *  The encoding matches the Varlink IDL emitted by `sdbus++ interface
 *  varlink-idl`:
 *
 *  - Integers are JSON numbers (range checked on decode).
 *  - Doubles are JSON numbers; NaN and infinities are encoded as `null`.
 *  - Strings, object paths and signatures are JSON strings.
 *  - Enumerations are the JSON string of the bare value name (ex. "Warning"
 *    rather than "xyz.openbmc_project.Logging.Entry.Level.Warning").
 *  - Unix FDs are passed out-of-band and encoded as an index into the file
 *    descriptors sent with the message.
 *  - Arrays and sets are JSON arrays.
 *  - Dictionaries with string-like, integer or enum keys are JSON objects
 *    (the key converted to a string); any other dictionary is an array of
 *    `{"key": K, "value": V}` objects.
 *  - Containers held directly in a container are wrapped in an object with
 *    a single member `value` (ex. `[{"value": [1, 2]}]`), since nested
 *    container types are not supported by all Varlink implementations.
 *  - Structs (std::tuple) are JSON objects with members `f0`, `f1`, ...
 *  - Variants are a JSON object with a single member, keyed by the D-Bus
 *    signature of the held alternative (ex. `{"x": 42}`).
 */
namespace sdbusplus::varlink
{

/** Thrown when a JSON value cannot be decoded into the expected type. */
class decode_error : public std::runtime_error
{
  public:
    explicit decode_error(const std::string& reason) :
        std::runtime_error(reason)
    {}
};

/** Thrown when a method parameter is missing or has an invalid value.
 *
 *  The service replies with `org.varlink.service.InvalidParameter`.
 */
class invalid_parameter : public std::runtime_error
{
  public:
    invalid_parameter(std::string parameter, const std::string& reason) :
        std::runtime_error("Invalid parameter '" + parameter + "': " + reason),
        parameter_(std::move(parameter))
    {}

    const std::string& parameter() const noexcept
    {
        return parameter_;
    }

  private:
    std::string parameter_;
};

/** File descriptors which accompany an outgoing message.
 *
 *  Encoded unix_fd values are dup'ed, so the encoder's copy remains owned by
 *  the caller (matching sd_bus_message_append semantics).  The context owns
 *  the duplicates until they are released for transmission.
 */
class encode_context
{
  public:
    encode_context() = default;
    encode_context(const encode_context&) = delete;
    encode_context& operator=(const encode_context&) = delete;
    encode_context(encode_context&& o) noexcept : fds(std::exchange(o.fds, {}))
    {}
    encode_context& operator=(encode_context&& o) noexcept
    {
        if (this != &o)
        {
            close_all();
            fds = std::exchange(o.fds, {});
        }
        return *this;
    }
    ~encode_context()
    {
        close_all();
    }

    /** Add (a duplicate of) an fd and return its index. */
    size_t add_fd(int fd)
    {
        int d = ::fcntl(fd, F_DUPFD_CLOEXEC, 3);
        if (d < 0)
        {
            throw std::system_error(errno, std::generic_category(),
                                    "Failed to dup unix_fd");
        }
        fds.push_back(d);
        return fds.size() - 1;
    }

    /** Release ownership of the fds (ex. to transmit them). */
    std::vector<int> release() noexcept
    {
        return std::exchange(fds, {});
    }

    const std::vector<int>& get() const noexcept
    {
        return fds;
    }

  private:
    void close_all() noexcept
    {
        for (auto fd : fds)
        {
            ::close(fd);
        }
        fds.clear();
    }

    std::vector<int> fds;
};

/** File descriptors which accompanied an incoming message.
 *
 *  The fds are not owned by the context; they remain valid for the duration
 *  of the method call (matching sd-bus semantics: dup any fd you need to
 *  keep).
 */
struct decode_context
{
    std::vector<int> fds;
};

template <typename T, typename Enable = void>
struct codec;

namespace details
{

template <typename T>
struct is_container : std::false_type
{};
template <typename T, typename A>
struct is_container<std::vector<T, A>> : std::true_type
{};
template <typename T, typename C, typename A>
struct is_container<std::set<T, C, A>> : std::true_type
{};
template <typename K, typename V, typename C, typename A>
struct is_container<std::map<K, V, C, A>> : std::true_type
{};

template <typename T>
inline constexpr bool is_container_v = is_container<std::decay_t<T>>::value;

template <typename T>
concept is_integer = std::is_integral_v<T> && !std::is_same_v<T, bool>;

template <typename T>
concept is_enum =
    std::is_enum_v<T> && message::details::has_convert_to_string_v<T> &&
    message::details::has_convert_from_string_v<T>;

template <typename T>
concept is_string_like =
    std::is_same_v<T, std::string> || std::is_same_v<T, object_path> ||
    std::is_same_v<T, message::signature>;

/** Types which can be used as a key in a JSON object. */
template <typename T>
concept is_map_key = is_integer<T> || is_enum<T> || is_string_like<T>;

inline const char* kind(const nlohmann::json& j)
{
    return j.type_name();
}

[[noreturn]] inline void wrong_type(const char* expected,
                                    const nlohmann::json& j)
{
    throw decode_error(
        std::string("expected ") + expected + ", got " + kind(j));
}

/** Encode a container element, wrapping nested containers. */
template <typename T>
nlohmann::json encode_element(const T& v, encode_context& ctx)
{
    if constexpr (is_container_v<T>)
    {
        return nlohmann::json{{"value", codec<T>::encode(v, ctx)}};
    }
    else
    {
        return codec<T>::encode(v, ctx);
    }
}

/** Decode a container element, unwrapping nested containers. */
template <typename T>
T decode_element(const nlohmann::json& j, decode_context& ctx)
{
    if constexpr (is_container_v<T>)
    {
        if (!j.is_object())
        {
            wrong_type("object", j);
        }
        auto it = j.find("value");
        if (it == j.end())
        {
            throw decode_error("missing member 'value'");
        }
        return codec<T>::decode(*it, ctx);
    }
    else
    {
        return codec<T>::decode(j, ctx);
    }
}

template <typename T>
std::string enum_prefix()
{
    // Generated enums always have a first value of 0, which is used to find
    // the "<interface>.<Enum>." prefix of the D-Bus string representation.
    auto s = message::details::convert_to_string<T>::op(static_cast<T>(0));
    return s.substr(0, s.rfind('.') + 1);
}

template <typename T>
std::string key_to_string(const T& k)
{
    if constexpr (is_integer<T>)
    {
        return std::to_string(k);
    }
    else if constexpr (is_enum<T>)
    {
        return codec<T>::encode_string(k);
    }
    else if constexpr (std::is_same_v<T, std::string>)
    {
        return k;
    }
    else
    {
        return k.str;
    }
}

template <typename T>
T key_from_string(const std::string& s, decode_context& ctx)
{
    if constexpr (is_integer<T>)
    {
        T value{};
        auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), value);
        if (ec != std::errc() || ptr != s.data() + s.size())
        {
            throw decode_error("invalid integer key '" + s + "'");
        }
        return value;
    }
    else
    {
        return codec<T>::decode(nlohmann::json(s), ctx);
    }
}

} // namespace details

/** bool */
template <>
struct codec<bool>
{
    static nlohmann::json encode(bool v, encode_context&)
    {
        return v;
    }
    static bool decode(const nlohmann::json& j, decode_context&)
    {
        if (!j.is_boolean())
        {
            details::wrong_type("bool", j);
        }
        return j.get<bool>();
    }
};

/** Integers (byte, int16, ..., uint64, size, ssize). */
template <typename T>
struct codec<T, std::enable_if_t<details::is_integer<T>>>
{
    static nlohmann::json encode(T v, encode_context&)
    {
        return v;
    }
    static T decode(const nlohmann::json& j, decode_context&)
    {
        if (j.is_number_unsigned())
        {
            auto v = j.get<uint64_t>();
            if (v > static_cast<uint64_t>(std::numeric_limits<T>::max()))
            {
                throw decode_error("integer out of range");
            }
            return static_cast<T>(v);
        }
        if (j.is_number_integer())
        {
            auto v = j.get<int64_t>();
            if constexpr (std::is_unsigned_v<T>)
            {
                if (v < 0 ||
                    static_cast<uint64_t>(v) >
                        static_cast<uint64_t>(std::numeric_limits<T>::max()))
                {
                    throw decode_error("integer out of range");
                }
            }
            else
            {
                if (v < static_cast<int64_t>(std::numeric_limits<T>::min()) ||
                    v > static_cast<int64_t>(std::numeric_limits<T>::max()))
                {
                    throw decode_error("integer out of range");
                }
            }
            return static_cast<T>(v);
        }
        details::wrong_type("integer", j);
    }
};

/** double; non-finite values are encoded as null. */
template <>
struct codec<double>
{
    static nlohmann::json encode(double v, encode_context&)
    {
        if (!std::isfinite(v))
        {
            return nullptr;
        }
        return v;
    }
    static double decode(const nlohmann::json& j, decode_context&)
    {
        if (j.is_null())
        {
            return std::numeric_limits<double>::quiet_NaN();
        }
        if (!j.is_number())
        {
            details::wrong_type("number", j);
        }
        return j.get<double>();
    }
};

/** std::string */
template <>
struct codec<std::string>
{
    static nlohmann::json encode(const std::string& v, encode_context&)
    {
        return v;
    }
    static std::string decode(const nlohmann::json& j, decode_context&)
    {
        if (!j.is_string())
        {
            details::wrong_type("string", j);
        }
        return j.get<std::string>();
    }
};

/** object_path and signature */
template <typename T>
struct codec<T, std::enable_if_t<std::is_same_v<T, object_path> ||
                                 std::is_same_v<T, message::signature>>>
{
    static nlohmann::json encode(const T& v, encode_context&)
    {
        return v.str;
    }
    static T decode(const nlohmann::json& j, decode_context&)
    {
        if (!j.is_string())
        {
            details::wrong_type("string", j);
        }
        T v;
        v.str = j.get<std::string>();
        return v;
    }
};

/** unix_fd: an index into the fds sent with the message. */
template <>
struct codec<message::unix_fd>
{
    static nlohmann::json encode(const message::unix_fd& v, encode_context& ctx)
    {
        return ctx.add_fd(v.fd);
    }
    static message::unix_fd decode(const nlohmann::json& j, decode_context& ctx)
    {
        decode_context unused{};
        auto idx = codec<size_t>::decode(j, unused);
        if (idx >= ctx.fds.size())
        {
            throw decode_error(
                "unix_fd index " + std::to_string(idx) + " out of range");
        }
        return message::unix_fd{ctx.fds[idx]};
    }
};

/** Generated enumerations: encoded as the bare value name. */
template <typename T>
struct codec<T, std::enable_if_t<details::is_enum<T>>>
{
    static std::string encode_string(T v)
    {
        auto s = message::details::convert_to_string<T>::op(v);
        return s.substr(s.rfind('.') + 1);
    }
    static nlohmann::json encode(T v, encode_context&)
    {
        return encode_string(v);
    }
    static T decode(const nlohmann::json& j, decode_context&)
    {
        if (!j.is_string())
        {
            details::wrong_type("string", j);
        }
        static const auto prefix = details::enum_prefix<T>();
        auto name = j.get<std::string>();
        auto v = message::details::convert_from_string<T>::op(prefix + name);
        if (!v)
        {
            throw decode_error("invalid enumeration value '" + name + "'");
        }
        return *v;
    }
};

/** std::vector and std::set: JSON arrays. */
template <typename C>
    struct codec < C,
    std::enable_if_t < !std::is_same_v<C, std::string> &&
        details::is_container_v<C> && !requires
{
    typename C::mapped_type;
} >>
{
    using value_type = typename C::value_type;

    static nlohmann::json encode(const C& v, encode_context& ctx)
    {
        auto j = nlohmann::json::array();
        for (const auto& e : v)
        {
            j.push_back(details::encode_element(e, ctx));
        }
        return j;
    }
    static C decode(const nlohmann::json& j, decode_context& ctx)
    {
        if (!j.is_array())
        {
            details::wrong_type("array", j);
        }
        C result{};
        for (const auto& e : j)
        {
            if constexpr (requires { result.push_back(value_type{}); })
            {
                result.push_back(details::decode_element<value_type>(e, ctx));
            }
            else
            {
                result.insert(details::decode_element<value_type>(e, ctx));
            }
        }
        return result;
    }
};

/** std::map: a JSON object, or an array of {key, value} objects. */
template <typename K, typename V, typename Cmp, typename A>
struct codec<std::map<K, V, Cmp, A>>
{
    using map_t = std::map<K, V, Cmp, A>;

    static nlohmann::json encode(const map_t& v, encode_context& ctx)
    {
        if constexpr (details::is_map_key<K>)
        {
            auto j = nlohmann::json::object();
            for (const auto& [key, value] : v)
            {
                j[details::key_to_string(key)] =
                    details::encode_element(value, ctx);
            }
            return j;
        }
        else
        {
            auto j = nlohmann::json::array();
            for (const auto& [key, value] : v)
            {
                j.push_back({{"key", codec<K>::encode(key, ctx)},
                             {"value", codec<V>::encode(value, ctx)}});
            }
            return j;
        }
    }

    static map_t decode(const nlohmann::json& j, decode_context& ctx)
    {
        map_t result{};
        if constexpr (details::is_map_key<K>)
        {
            if (!j.is_object())
            {
                details::wrong_type("object", j);
            }
            for (const auto& [key, value] : j.items())
            {
                result.emplace(details::key_from_string<K>(key, ctx),
                               details::decode_element<V>(value, ctx));
            }
        }
        else
        {
            if (!j.is_array())
            {
                details::wrong_type("array", j);
            }
            for (const auto& e : j)
            {
                if (!e.is_object() || !e.contains("key") ||
                    !e.contains("value"))
                {
                    throw decode_error("expected {key, value} object");
                }
                result.emplace(codec<K>::decode(e.at("key"), ctx),
                               codec<V>::decode(e.at("value"), ctx));
            }
        }
        return result;
    }
};

/** std::tuple (D-Bus struct): {"f0": ..., "f1": ...} */
template <typename... Ts>
struct codec<std::tuple<Ts...>>
{
    using tuple_t = std::tuple<Ts...>;

    static nlohmann::json encode(const tuple_t& v, encode_context& ctx)
    {
        auto j = nlohmann::json::object();
        [&]<size_t... I>(std::index_sequence<I...>) {
            ((j["f" + std::to_string(I)] =
                  codec<std::tuple_element_t<I, tuple_t>>::encode(
                      std::get<I>(v), ctx)),
             ...);
        }(std::index_sequence_for<Ts...>{});
        return j;
    }

    static tuple_t decode(const nlohmann::json& j, decode_context& ctx)
    {
        if (!j.is_object())
        {
            details::wrong_type("object", j);
        }
        return [&]<size_t... I>(std::index_sequence<I...>) {
            return tuple_t{field<I>(j, ctx)...};
        }(std::index_sequence_for<Ts...>{});
    }

  private:
    template <size_t I>
    static auto field(const nlohmann::json& j, decode_context& ctx)
    {
        using T = std::tuple_element_t<I, tuple_t>;
        auto name = "f" + std::to_string(I);
        auto it = j.find(name);
        if (it == j.end())
        {
            if constexpr (std::is_same_v<T, double>)
            {
                return std::numeric_limits<double>::quiet_NaN();
            }
            else
            {
                throw decode_error("missing member '" + name + "'");
            }
        }
        return codec<T>::decode(*it, ctx);
    }
};

/** std::variant: {"<D-Bus signature>": value} */
template <typename... Ts>
struct codec<std::variant<Ts...>>
{
    using variant_t = std::variant<Ts...>;

    template <typename T>
    static std::string signature()
    {
        static constexpr auto sig =
            utility::tuple_to_array(message::types::type_id<T>());
        return std::string(sig.data());
    }

    static nlohmann::json encode(const variant_t& v, encode_context& ctx)
    {
        return std::visit(
            [&](const auto& value) {
                using T = std::decay_t<decltype(value)>;
                return nlohmann::json{
                    {signature<T>(), codec<T>::encode(value, ctx)}};
            },
            v);
    }

    static variant_t decode(const nlohmann::json& j, decode_context& ctx)
    {
        if (!j.is_object() || j.size() != 1)
        {
            throw decode_error("expected variant object with a single member");
        }
        const auto& sig = j.begin().key();
        const auto& value = j.begin().value();

        std::optional<variant_t> result{};
        std::string last_error = "no alternative with signature '" + sig + "'";

        // Several alternatives may share a signature (ex. string and an
        // enumeration); use the first which successfully decodes.
        auto try_one = [&]<typename T>() {
            if (result || signature<T>() != sig)
            {
                return;
            }
            try
            {
                result.emplace(std::in_place_type<T>,
                               codec<T>::decode(value, ctx));
            }
            catch (const decode_error& e)
            {
                last_error = e.what();
            }
        };
        (try_one.template operator()<Ts>(), ...);

        if (!result)
        {
            throw decode_error(last_error);
        }
        return std::move(*result);
    }
};

/** Encode a value with the Varlink encoding. */
template <typename T>
nlohmann::json encode(const T& v, encode_context& ctx)
{
    return codec<std::decay_t<T>>::encode(v, ctx);
}

/** Decode a value with the Varlink encoding. */
template <typename T>
T decode(const nlohmann::json& j, decode_context& ctx)
{
    return codec<T>::decode(j, ctx);
}

/** Decode a required member of a parameters object.
 *
 *  @throws invalid_parameter if the member is missing or invalid.
 */
template <typename T>
T decode_field(const nlohmann::json& params, const char* name,
               decode_context& ctx)
{
    auto it = params.find(name);
    if (it == params.end() || it->is_null())
    {
        if constexpr (std::is_same_v<T, double>)
        {
            // Double fields are nullable ('?float'), null meaning NaN.
            return std::numeric_limits<double>::quiet_NaN();
        }
        else
        {
            throw invalid_parameter(name, "missing");
        }
    }
    try
    {
        return codec<T>::decode(*it, ctx);
    }
    catch (const decode_error& e)
    {
        throw invalid_parameter(name, e.what());
    }
}

/** Decode an optional member of a parameters object.
 *
 *  @return std::nullopt if the member is missing or null.
 *  @throws invalid_parameter if the member is invalid.
 */
template <typename T>
std::optional<T> decode_optional_field(const nlohmann::json& params,
                                       const char* name, decode_context& ctx)
{
    auto it = params.find(name);
    if (it == params.end() || it->is_null())
    {
        return std::nullopt;
    }
    try
    {
        return codec<T>::decode(*it, ctx);
    }
    catch (const decode_error& e)
    {
        throw invalid_parameter(name, e.what());
    }
}

} // namespace sdbusplus::varlink

#pragma once
#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#include <sdbusplus/exception.hpp>
#include <sdbusplus/message.hpp>
#include <sdbusplus/utility/dedup_variant.hpp>

% for h in interface.cpp_includes():
#include <${h}>
% endfor
<%
    def setOfPropertyTypes():
        return set(p.cppTypeParam(interface.name) for p in
                   interface.properties);
%>\

namespace sdbusplus::common::${interface.cppNamespace()}
{

struct ${interface.classname}
{
    static constexpr auto interface = "${interface.name}";

    % for e in interface.enums:
    enum class ${e.name}
    {
        % for v in e.values:
        ${v.name},
        % endfor
    };
    % endfor

    % if interface.properties:
    struct properties_t
    {
        % for p in interface.properties:
        ${p.cppTypeParam(interface.name)} ${p.snake_case}${p.default_value(interface.name)};
        % endfor

        /** Unpack properties from a map-like (name to PropertiesVariant). */
        template <typename M>
        static properties_t unpack(const M&);

        /** The interface class type which owns this properties_t. */
        using interface_type = ${interface.classname};
    % if not any(p.is_variant() for p in interface.properties) and not interface.methods:
        /** True if this properties_t can be used as a JSON-serializable
         *  "plain data" extension on an event. */
        static constexpr bool is_extension = true;
    % endif
    };

    using PropertiesVariant = sdbusplus::utility::dedup_variant_t<
        ${",\n        ".join(sorted(setOfPropertyTypes()))}>;
    % else:
    using properties_t = std::nullopt_t;
    % endif

    % if interface.methods:
% for method in interface.methods:
${method.render(loader, "method.common.tag.hpp.mako", method=method, interface=interface)}\
% endfor

    struct method_names
    {
        % for method in interface.methods:
        static constexpr auto ${method.snake_case} = ${method.snake_case}_t::name;
        % endfor
    };

    % endif
\
    % if interface.signals:
    struct signal_names
    {
        % for signal in interface.signals:
        static constexpr auto ${signal.snake_case} = "${signal.name}";
        % endfor
    };

    % endif
\
    % for p in interface.paths:
        % if p.description:
    /** ${p.description.strip()} */
        % endif
        % if len(p.segments) == 0:
    static constexpr auto ${p.snake_case} = "${p.value}";
        % else:
    struct ${p.snake_case}
    {
        static constexpr auto value = "${p.value}";
            % for s in p.segments:
                % if s.description:
        /** ${s.description.strip()} */
                % endif
        static constexpr auto ${s.snake_case} = "${s.value}";
            % endfor
    };
        % endif
    % endfor
    % for s in interface.service_names:
        % if s.description:
    /** ${s.description.strip()} */
        % endif
    static constexpr auto ${s.snake_case} = "${s.value}";
    % endfor

    % if interface.properties:
% for p in interface.properties:
${p.render(loader, "property.common.tag.hpp.mako", property=p, interface=interface)}\
% endfor

    struct property_names
    {
        % for p in interface.properties:
        static constexpr auto ${p.snake_case} = ${p.snake_case}_t::name;
        % endfor
    };
    % endif

    % for e in interface.enums:
    /** @brief Convert a string to an appropriate enum value.
     *  @param[in] s - The string to convert in the form of
     *                 "${interface.name}.<value name>"
     *  @return - The enum value.
     *
     *  @note Throws if string is not a valid mapping.
     */
    static ${e.name} convert${e.name}FromString(const std::string& s);

    /** @brief Convert a string to an appropriate enum value.
     *  @param[in] s - The string to convert in the form of
     *                 "${interface.name}.<value name>"
     *  @return - The enum value or std::nullopt
     */
    static std::optional<${e.name}>
        convertStringTo${e.name}(const std::string& s) noexcept;

    /** @brief Convert an enum value to a string.
     *  @param[in] e - The enum to convert to a string.
     *  @return - The string conversion in the form of
     *            "${interface.name}.<value name>"
     */
    static std::string convert${e.name}ToString(${e.name} e);
    % endfor
};

    % if interface.properties and not any(p.is_variant() for p in interface.properties):
/** JSON serialization for ${interface.classname}::properties_t. */
void to_json(nlohmann::json& j, const ${interface.classname}::properties_t& v);
void from_json(const nlohmann::json& j, ${interface.classname}::properties_t& v);
    % endif

% for e in interface.enums:
/* Specialization of sdbusplus::common::convertForMessage
 * for enum-type ${interface.classname}::${e.name}.
 *
 * This converts from the enum to a constant string representing the enum.
 *
 * @param[in] e - Enum value to convert.
 * @return string representing the name for the enum value.
 */
inline std::string convertForMessage(${interface.classname}::${e.name} e)
{
    return ${interface.classname}::convert${e.name}ToString(e);
}

/** JSON serialization for enum-type ${interface.classname}::${e.name} */
void to_json(nlohmann::json& j, ${interface.classname}::${e.name} e);
void from_json(const nlohmann::json& j, ${interface.classname}::${e.name}& e);
% endfor

    % for e in interface.enums:

namespace details
{
using namespace std::literals::string_view_literals;

/** String to enum mapping for ${interface.classname}::${e.name} */
inline constexpr std::array mapping${interface.classname}${e.name} = {
    % for v in e.values:
    std::make_tuple("${interface.name}.${e.name}.${v.name}"sv,
                    ${interface.classname}::${e.name}::${v.name} ),
    % endfor
};
} //  namespace details

/** @brief ADL-style string conversion for ${interface.classname}::${e.name}.
 *
 *  Found by argument-dependent lookup; the canonical point that
 *  `convert${e.name}ToString` and `message::convert_to_string` redirect to.
 *  Downstream generic `to_string` overloads must exclude sdbusplus enums
 *  (e.g. `requires(!sdbusplus_enum<V>)`) or the overloads are ambiguous.
 */
inline std::string to_string(${interface.classname}::${e.name} v)
{
    auto i = std::find_if(std::begin(details::mapping${interface.classname}${e.name}),
                          std::end(details::mapping${interface.classname}${e.name}),
                          [v](auto& e){ return v == std::get<1>(e); });

    if (i == std::end(details::mapping${interface.classname}${e.name}))
    {
        throw std::invalid_argument(std::to_string(std::to_underlying(v)));
    }
    return std::string(std::get<0>(*i));
}

/** @brief ADL-style string-to-enum conversion.
 *
 *  Call as `from_string(s, std::type_identity<Enum>{})`. The tag keeps
 *  overloads for multiple enums in one namespace overloadable. Canonical
 *  point for `convertStringTo${e.name}` and `message::convert_from_string`.
 */
inline std::optional<${interface.classname}::${e.name}> from_string(
    const std::string& s,
    std::type_identity<${interface.classname}::${e.name}>)
{
    auto i = std::find_if(std::begin(details::mapping${interface.classname}${e.name}),
                          std::end(details::mapping${interface.classname}${e.name}),
                          [&s](auto& e){ return s == std::get<0>(e); } );

    if (std::end(details::mapping${interface.classname}${e.name}) == i)
    {
        return std::nullopt;
    }
    else
    {
        return std::get<1>(*i);
    }
}

inline auto ${interface.classname}::convertStringTo${e.name}(const std::string& s) noexcept
    -> std::optional<${e.name}>
{
    return from_string(s, std::type_identity<${e.name}>{});
}

inline auto ${interface.classname}::convert${e.name}FromString(const std::string& s) -> ${e.name}
{
    auto r = from_string(s, std::type_identity<${e.name}>{});

    if (!r)
    {
        throw ::sdbusplus::error::xyz::openbmc_project::sdbusplus::Error::
            InvalidEnumString();
    }
    else
    {
        return *r;
    }
}

inline std::string ${interface.classname}::convert${e.name}ToString(
    ${interface.classname}::${e.name} v)
{
    return to_string(v);
}
    % endfor

% if interface.properties:
template <typename M>
inline auto ${interface.classname}::properties_t::unpack(const M& m) ->
    ${interface.classname}::properties_t
{
   properties_t result;
   for (const auto& [property, value] : m)
   {
        std::visit(
            [&](auto v) {
                % for p in interface.properties:
                if (property == "${p.name}")
                {
                    if constexpr (std::is_same_v<std::decay_t<decltype(v)>,
                                                 ${p.cppTypeParam(interface.name)}>)
                    {
                        result.${p.snake_case} = v;
                        return;
                    }
                    else
                    {
                        throw ::sdbusplus::error::xyz::openbmc_project::
                            sdbusplus::Error::UnpackPropertyError(
                                "PROPERTY_NAME", property, "REASON",
                                "wrongType");
                    }
                }
                % endfor
            }, value);
    }
    return result;
}
% endif

} // sdbusplus::common::${interface.cppNamespace()}

namespace sdbusplus::message::details
{
// Explicit opt-ins for generated enums.
    % for e in interface.enums:
// Explicit marker: this enum uses the ADL `to_string`/`from_string`
// customization points in the message codec. A bare `to_string` on some
// other type does not opt that type in.
template <>
inline constexpr bool
    is_sdbusplus_enum_v<common::${interface.cppNamespacedClass()}::${e.name}> =
        true;
    % endfor
} // namespace sdbusplus::message::details

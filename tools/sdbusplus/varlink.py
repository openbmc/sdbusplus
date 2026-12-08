"""Translation of sdbus++ interface YAML into the Varlink interface model.

D-Bus and Varlink differ in a few important ways, and this module is where
those differences are resolved:

  - Varlink interface names are lower-case and may not contain '_', so
    `xyz.openbmc_project.Logging.Entry` becomes
    `xyz.openbmc-project.logging.entry`.
  - Varlink has no object paths.  Every generated method takes an optional
    `path` parameter which selects the object; it may be omitted when the
    service only has a single object implementing the interface.
  - Varlink has no properties or signals.  Properties are exposed via
    `GetProperties`, `SetProperties` and the streaming `WatchProperties`
    methods.  Each signal `Foo` is exposed as a streaming `WatchFoo` method.
  - Varlink interfaces cannot reference types from other interfaces, so
    enumerations from other D-Bus interfaces are copied into the generated
    interface under a unique local name.
  - Varlink has no sum types, so D-Bus variants are encoded as an `object`
    containing a single member, keyed by the D-Bus signature of the held
    alternative (ex. `{"x": 42}` or `{"s": "foo"}`).
  - D-Bus structs (tuples) become anonymous Varlink structs with the fields
    `f0`, `f1`, ...
  - Dictionaries with string-like or integer keys become Varlink maps (the key
    is converted to a string); any other key type becomes an array of
    `(key, value)` structs.
  - Unix file descriptors are passed out-of-band (SCM_RIGHTS) and are
    represented in the JSON as an integer index into the file descriptors
    sent alongside the message (the same convention used by systemd).
"""

import re

import inflection

INTERFACE_RE = re.compile(
    r"^[a-z]([-]*[a-z0-9])*(\.[a-z0-9]([-]*[a-z0-9])*)+$"
)
NAME_RE = re.compile(r"^[A-Z][A-Za-z0-9]*$")
FIELD_RE = re.compile(r"^[A-Za-z]([_]?[A-Za-z0-9])*$")

# Name of the object-selector parameter added to every method.  This contains
# an '_' so that it cannot collide with the (CamelCase) D-Bus member names.
PATH_FIELD = "object_path"

# Errors which are part of every generated interface.
BUILTIN_ERRORS = [
    (
        "NoSuchObject",
        "object_path: string",
        "No object implementing this interface exists at 'object_path'.",
    ),
    (
        "ObjectRequired",
        "",
        "The 'object_path' parameter was omitted but the service does not "
        "have exactly one object implementing this interface.",
    ),
    (
        "Failed",
        "name: string, message: string",
        "The method failed with an error which is not otherwise declared "
        "by this interface; 'name' is the D-Bus error name.",
    ),
]

SIMPLE_TYPES = {
    "byte": "int",
    "boolean": "bool",
    "int16": "int",
    "uint16": "int",
    "int32": "int",
    "uint32": "int",
    "int64": "int",
    "uint64": "int",
    "size": "int",
    "ssize": "int",
    "double": "float",
    "unixfd": "int",
    "string": "string",
    "object_path": "string",
    "signature": "string",
}

# Key types which can be represented as a Varlink (string-keyed) map.
MAP_KEY_TYPES = frozenset(
    {
        "byte",
        "int16",
        "uint16",
        "int32",
        "uint32",
        "int64",
        "uint64",
        "size",
        "ssize",
        "string",
        "object_path",
        "signature",
        "enum",
    }
)


def interface_name(dbus_name):
    """Convert a D-Bus interface name into a Varlink interface name."""
    name = dbus_name.lower().replace("_", "-")
    if not INTERFACE_RE.match(name):
        raise ValueError(
            f"Cannot convert '{dbus_name}' into a valid Varlink interface "
            f"name (got '{name}')."
        )
    return name


def interface_file(dbus_name):
    """Name of the IDL file for a D-Bus interface."""
    return interface_name(dbus_name) + ".varlink"


def comment(text, indent=""):
    """Format a description as a Varlink comment block."""
    if not text:
        return ""
    lines = [line.rstrip() for line in str(text).strip().splitlines()]
    return "".join(f"{indent}#{' ' if line else ''}{line}\n" for line in lines)


class VarlinkField(object):
    """A named field in a Varlink struct (parameter, return, property)."""

    def __init__(self, name, idl_type, description="", element=None):
        self.name = name
        # JSON cannot represent NaN or infinities, which are common in D-Bus
        # (ex. sensor values), so they are encoded as null and every float
        # field is nullable.
        if idl_type == "float":
            idl_type = "?float"
        self.idl_type = idl_type
        self.description = description
        self.element = element


class VarlinkMethod(object):
    """A Varlink method generated from a D-Bus element."""

    def __init__(self, name, kind, element, inputs, outputs, description):
        self.name = name
        # One of 'method', 'signal', 'get', 'set', 'watch', 'list'.
        self.kind = kind
        self.element = element
        self.inputs = inputs
        self.outputs = outputs
        self.description = description

    def streams(self):
        return self.kind in ("signal", "watch")


class VarlinkError(object):
    def __init__(self, name, fields, description, dbus_name=None):
        self.name = name
        self.fields = fields
        self.description = description
        self.dbus_name = dbus_name


class VarlinkStruct(object):
    def __init__(self, name, fields):
        self.name = name
        self.fields = fields


class VarlinkEnum(object):
    def __init__(self, name, values, description, dbus_name):
        self.name = name
        self.values = values
        self.description = description
        self.dbus_name = dbus_name


class VarlinkInterface(object):
    """The Varlink view of an sdbus++ Interface."""

    def __init__(self, interface, rootdir):
        self.interface = interface
        self.rootdir = rootdir
        self.name = interface_name(interface.name)
        self.filename = self.name + ".varlink"

        self._type_names = set()
        self._foreign_enums = {}
        self._struct_types = {}
        self.enums = []
        self.structs = []

        # Local enumerations keep their name.
        for e in interface.enums:
            self.__check(NAME_RE, e.name, "enumeration")
            for v in e.values:
                self.__check(FIELD_RE, v.name, f"value of enum {e.name}")
            self._type_names.add(e.name)
            self.enums.append(
                VarlinkEnum(
                    e.name,
                    [v.name for v in e.values],
                    e.description,
                    f"{interface.name}.{e.name}",
                )
            )
        self._type_names.add("Properties")

        self.properties = []
        for p in interface.properties:
            self.__check_field(p.name, "property")
            self.properties.append(
                VarlinkField(p.name, self.idl_type(p), p.description, p)
            )

        self.writable = [
            f
            for f in self.properties
            if "const" not in f.element.flags
            and "readonly" not in f.element.flags
        ]

        self.methods = []
        self.__build_methods()
        self.errors = []
        self.__build_errors()

    # --- Validation helpers -------------------------------------------------

    def __check(self, regex, name, what):
        if not isinstance(name, str) or not regex.match(name):
            raise ValueError(
                f"{self.interface.name}: {what} '{name}' is not a valid "
                "Varlink identifier."
            )

    def __check_field(self, name, what):
        self.__check(FIELD_RE, name, what)

    @staticmethod
    def member_name(name):
        """Varlink member names must start with an upper-case letter."""
        return name[0].upper() + name[1:] if name else name

    # --- Types --------------------------------------------------------------

    def idl_type(self, prop, hint=None):
        hint = self.member_name(hint or prop.name)
        return self.__idl_type(prop.type_tuple(), hint)

    def __idl_type(self, tt, hint, register_only=False):
        """Convert a type-tuple into a Varlink type.

        hint - Base name for any struct types which must be created.
        register_only - Only register enumerations (used for variants,
                        which are represented as 'object').
        """
        kind, rest = tt
        if kind in SIMPLE_TYPES:
            return SIMPLE_TYPES[kind]
        if kind in ("array", "set"):
            return "[]" + self.__element_type(rest[0], hint, register_only)
        if kind == "dict":
            key, value = rest
            if key[0] in MAP_KEY_TYPES:
                if key[0] == "enum":
                    # Register the enum even though the key is a string.
                    self.__enum_type(key[1][0][0])
                return "[string]" + self.__element_type(
                    value, hint, register_only
                )
            fields = [
                ("key", self.__idl_type(key, hint + "Key", register_only)),
                (
                    "value",
                    self.__idl_type(value, hint + "Value", register_only),
                ),
            ]
            if register_only:
                return "object"
            return "[]" + self.__struct_type(hint + "Entry", fields)
        if kind == "struct":
            fields = [
                (f"f{i}", self.__idl_type(t, f"{hint}F{i}", register_only))
                for i, t in enumerate(rest)
            ]
            if register_only:
                return "object"
            return self.__struct_type(hint + "Struct", fields)
        if kind == "variant":
            for t in rest:
                self.__idl_type(t, hint, register_only=True)
            return "object"
        if kind == "enum":
            return self.__enum_type(rest[0][0])
        raise ValueError(f"Unsupported type {kind}")

    def __element_type(self, tt, hint, register_only):
        """Convert the element type of a container (array, set, dict).

        Nested containers (ex. `[][]int`) are valid Varlink but are not
        supported by all implementations (ex. systemd), so a container held
        directly in a container is wrapped in a struct with a single field
        named 'value'.
        """
        t = self.__idl_type(tt, hint, register_only)
        if tt[0] not in ("array", "set", "dict") or register_only:
            return t
        return self.__struct_type(hint + "Item", [("value", t)])

    def __struct_type(self, hint, fields):
        """Get (or create) a named struct type for a D-Bus struct.

        Anonymous Varlink structs which reference named types are not
        supported by all implementations (ex. systemd), so every D-Bus struct
        becomes a named type.  Structs with identical layouts share a type.
        """
        key = tuple(fields)
        if key in self._struct_types:
            return self._struct_types[key].name

        name = re.sub(r"[^A-Za-z0-9]", "", hint)
        candidate, i = name, 2
        while candidate in self._type_names:
            candidate = f"{name}{i}"
            i += 1
        self._type_names.add(candidate)

        t = VarlinkStruct(candidate, [VarlinkField(n, t) for n, t in fields])
        self._struct_types[key] = t
        self.structs.append(t)
        return candidate

    def __enum_type(self, enum_type):
        if enum_type.startswith("self."):
            name = enum_type[len("self.") :]
            if name not in [e.name for e in self.interface.enums]:
                raise ValueError(
                    f"{self.interface.name}: unknown enumeration '{name}'"
                )
            return name

        if enum_type in self._foreign_enums:
            return self._foreign_enums[enum_type].name

        iface_name, _, enum_name = enum_type.rpartition(".")
        # Import here to avoid a circular import.
        from .interface import Interface

        other = Interface.load(iface_name, self.rootdir, None)
        matches = [e for e in other.enums if e.name == enum_name]
        if not matches:
            raise ValueError(
                f"{self.interface.name}: unknown enumeration '{enum_type}'"
            )
        e = matches[0]

        # Pick a unique local name: Enum, ClassEnum, NsClassEnum, ...
        parts = [inflection.camelize(p) for p in iface_name.split(".")]
        candidates = [enum_name] + [
            "".join(parts[-i:]) + enum_name for i in range(1, len(parts) + 1)
        ]
        name = None
        for c in candidates:
            c = re.sub(r"[^A-Za-z0-9]", "", c)
            if c not in self._type_names:
                name = c
                break
        if name is None:
            raise ValueError(f"Cannot find a unique name for {enum_type}")

        self._type_names.add(name)
        venum = VarlinkEnum(
            name, [v.name for v in e.values], e.description, enum_type
        )
        self._foreign_enums[enum_type] = venum
        self.enums.append(venum)
        return name

    # --- Members ------------------------------------------------------------

    def __path_field(self):
        return VarlinkField(
            PATH_FIELD,
            "?string",
            "Object path; optional if there is only one object.",
        )

    def __fields(self, props, prefix_fallback):
        fields = []
        for i, p in enumerate(props):
            name = p.name
            if name == "unnamed":
                name = (
                    prefix_fallback
                    if len(props) == 1
                    else (f"{prefix_fallback}{i}")
                )
            self.__check_field(name, "parameter")
            if name == PATH_FIELD:
                raise ValueError(
                    f"{self.interface.name}: parameter name '{name}' "
                    "conflicts with the Varlink object selector."
                )
            fields.append(
                VarlinkField(name, self.idl_type(p, name), p.description, p)
            )
        return fields

    def __build_methods(self):
        iface = self.interface
        path = self.__path_field()

        self.methods.append(
            VarlinkMethod(
                "ListObjects",
                "list",
                None,
                [],
                [
                    VarlinkField(
                        "paths",
                        "[]string",
                        "Paths of all objects implementing this interface.",
                    )
                ],
                "List the objects implementing this interface.",
            )
        )
        props = VarlinkField("properties", "Properties")
        if self.properties:
            self.methods.append(
                VarlinkMethod(
                    "GetProperties",
                    "get",
                    None,
                    [path],
                    [props],
                    "Get the value of all properties of an object.",
                )
            )
        if self.writable:
            self.methods.append(
                VarlinkMethod(
                    "SetProperties",
                    "set",
                    None,
                    [path]
                    + [
                        VarlinkField(
                            f.name,
                            "?" + f.idl_type.lstrip("?"),
                            f.description,
                            f.element,
                        )
                        for f in self.writable
                    ],
                    [],
                    "Set the value of one or more writable properties of an "
                    "object; omitted properties are left unchanged.",
                )
            )
        if self.properties:
            self.methods.append(
                VarlinkMethod(
                    "WatchProperties",
                    "watch",
                    None,
                    [path],
                    [
                        props,
                        VarlinkField(
                            "changed",
                            "[]string",
                            "Names of the properties changed since the "
                            "previous reply (all properties in the first "
                            "reply).",
                        ),
                    ],
                    "Get the properties of an object and, when called with "
                    "'more', a further reply each time a property changes.",
                )
            )

        for m in iface.methods:
            name = self.member_name(m.name)
            self.__check(NAME_RE, name, "method")
            self.methods.append(
                VarlinkMethod(
                    name,
                    "method",
                    m,
                    [path] + self.__fields(m.parameters, "arg"),
                    self.__fields(m.returns, "result"),
                    m.description,
                )
            )

        for s in iface.signals:
            name = "Watch" + self.member_name(s.name)
            self.__check(NAME_RE, name, "signal")
            self.methods.append(
                VarlinkMethod(
                    name,
                    "signal",
                    s,
                    [path],
                    self.__fields(s.properties, "arg"),
                    f"Receive the '{s.name}' signal; must be called with "
                    f"'more'.\n\n{s.description.strip()}",
                )
            )

        seen = set()
        for m in self.methods:
            if m.name in seen:
                raise ValueError(
                    f"{iface.name}: Varlink method name '{m.name}' is "
                    "generated more than once."
                )
            seen.add(m.name)

    def __build_errors(self):
        names = set()
        for name, fields, desc in BUILTIN_ERRORS:
            names.add(name)
            self.errors.append(VarlinkError(name, fields, desc))

        dbus_errors = []
        for e in self.interface.methods + self.interface.properties:
            for err in e.errors:
                err = err.replace("self.", self.interface.name + ".")
                if err not in dbus_errors:
                    dbus_errors.append(err)

        for err in sorted(dbus_errors):
            parts = err.split(".")
            # Old-style errors are 'ns.Iface.Error.Name'; skip the 'Error'.
            ctx = [p for p in parts[:-1] if p != "Error"]
            candidates = [parts[-1]] + [
                "".join(inflection.camelize(p) for p in ctx[-i:]) + parts[-1]
                for i in range(1, len(ctx) + 1)
            ]
            name = None
            for c in candidates:
                c = re.sub(r"[^A-Za-z0-9]", "", c)
                if c not in names:
                    name = c
                    break
            if name is None:
                raise ValueError(f"Cannot find a unique name for {err}")
            names.add(name)
            self.errors.append(
                VarlinkError(
                    name,
                    "message: ?string",
                    f"Maps the D-Bus error {err}.",
                    dbus_name=err,
                )
            )

    def check_cpp_names(self):
        """Check that the generated C++ client member names are unique.

        Raises ValueError (which results in an '#error' header) on conflict.
        """
        names = ["list_objects"]
        if self.properties:
            names += ["properties", "watch_properties"]
        names += [f.element.snake_case for f in self.writable]
        names += [
            m.element.snake_case for m in self.methods if m.kind == "method"
        ]
        names += [
            "watch_" + m.element.snake_case
            for m in self.methods
            if m.kind == "signal"
        ]
        seen = set()
        for n in names:
            if n in seen:
                raise ValueError(
                    f"{self.interface.name}: generated C++ member '{n}' "
                    "is not unique."
                )
            seen.add(n)

    # --- Rendering helpers --------------------------------------------------

    @staticmethod
    def comment(text, indent=""):
        return comment(text, indent)

    @staticmethod
    def struct(fields, indent="    "):
        """Format a list of fields as a Varlink struct."""
        if not fields:
            return "()"
        if not any(f.description for f in fields):
            short = (
                "("
                + ", ".join(f"{f.name}: {f.idl_type}" for f in fields)
                + ")"
            )
            if len(short) <= 60:
                return short
        body = ",\n".join(
            comment(f.description, indent) + f"{indent}{f.name}: {f.idl_type}"
            for f in fields
        )
        return "(\n" + body + "\n" + indent[:-4] + ")"

    def method_for(self, kind, element=None):
        for m in self.methods:
            if m.kind == kind and m.element is element:
                return m
        return None


def cpp_string_literal_delimiter(text):
    """Find a raw-string delimiter which does not appear in text."""
    delim = "varlink"
    while f'){delim}"' in text:
        delim += "_"
    return delim

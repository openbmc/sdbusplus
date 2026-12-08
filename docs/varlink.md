# Varlink bindings

In addition to D-Bus bindings, `sdbus++` can generate [Varlink][varlink]
bindings from the same [interface YAML](yaml/interface.md). This allows an
object implemented with the `sdbusplus::aserver` bindings to be exposed over a
Varlink unix socket as well as (or instead of) D-Bus, and provides typed
clients for those sockets.

[varlink]: https://varlink.org

## Generated files

For an interface `xyz.openbmc_project.Example`:

- `sdbus++ interface varlink-idl xyz.openbmc_project.Example` generates the
  Varlink interface description (IDL), named
  `xyz.openbmc-project.example.varlink`.
- `sdbus++ interface varlink-header xyz.openbmc_project.Example` generates
  `xyz/openbmc_project/Example/varlink.hpp`, containing:
  - `sdbusplus::varlink::common::<ns>::Example` - the interface name, IDL
    description and error mapping.
  - `sdbusplus::varlink::aserver::<ns>::Example<Object>` - an adaptor exposing
    an `sdbusplus::aserver` object via a `sdbusplus::varlink::service`.
  - `sdbusplus::varlink::client::<ns>::Example` - a typed client.

When using `sdbus++-gen-meson`, `varlink.hpp` is generated with the other C++
headers, and IDL files are generated (and installed into `share/varlink`) when
the repository sets `should_generate_varlink = true`.

## Mapping D-Bus to Varlink

Varlink and D-Bus have different models, so the following translation is
applied. Each generated IDL is self-contained and passes
`varlinkctl validate-idl`.

| D-Bus                                | Varlink                                                    |
| ------------------------------------ | ---------------------------------------------------------- |
| Interface `xyz.openbmc_project.Foo`  | Interface `xyz.openbmc-project.foo` (lower-case, `_`->`-`) |
| Object path                          | `object_path: ?string` parameter on every method           |
| Properties                           | `GetProperties`, `SetProperties` and `WatchProperties`     |
| Method `Foo` (or `foo`)              | Method `Foo`                                               |
| Signal `Foo`                         | Streaming method `WatchFoo` (call with `more`)             |
| Errors listed by methods/properties  | Errors (`message: ?string`), plus `Failed(name, message)`  |
| Enumeration (local or other iface)   | Enum type (other interfaces' enums are copied locally)     |
| byte, int*, uint*, size, ssize       | `int`                                                      |
| double                               | `?float` (NaN and infinities are encoded as `null`)        |
| string, object_path, signature       | `string`                                                   |
| unixfd                               | `int`: index of an fd passed with the message (SCM_RIGHTS) |
| array, set                           | `[]T`                                                      |
| dict with string/integer/enum keys   | `[string]T`                                                |
| dict with any other key              | `[]Entry` where `type Entry (key: K, value: V)`            |
| struct                               | Named struct type with fields `f0`, `f1`, ...              |
| variant                              | `object` with one member named by the D-Bus signature      |

Additional details:

- `object_path` may be omitted if the service has exactly one object
  implementing the interface; otherwise `ObjectRequired` is returned. Unknown
  paths return `NoSuchObject`.
- Every interface has `ListObjects() -> (paths: []string)`.
- `WatchProperties` replies with all properties and, when called with `more`,
  a further reply (with the names of the changed properties) every time a
  property changes.
- A container held directly in a container (ex. `array[array[int32]]`) is
  wrapped in a struct with a single `value` field, since nested container types
  are not supported by all Varlink implementations (including systemd).
- A variant is encoded as `{"<signature>": value}`, ex. `{"x": 42}` or
  `{"s": "text"}`.
- Exceptions thrown by method implementations are mapped to the declared
  errors when the D-Bus error name matches, to `Failed` otherwise.
- If an interface cannot be represented in Varlink (ex. an invalid member
  name), `varlink.hpp` contains an `#error` so that only users of it fail to
  build.

## Server

The service runs on the `sdbusplus::async::context`. Objects are regular
`sdbusplus::aserver` objects; the adaptor forwards property reads and writes
(via the aserver getters/setters, so `get_property` / `set_property` overrides
apply), method calls (`method_call` overloads, synchronous or returning a
`task`) and signals.

```cpp
#include <sdbusplus/async.hpp>
#include <sdbusplus/varlink/service.hpp>
#include <xyz/openbmc_project/Example/aserver.hpp>
#include <xyz/openbmc_project/Example/varlink.hpp>

struct Example;
using ExampleBase =
    sdbusplus::async::server_t<Example,
                               sdbusplus::aserver::xyz::openbmc_project::Example>;

struct Example : ExampleBase
{
    using ExampleBase::ExampleBase;

    auto method_call(do_something_t, int32_t value)
        -> sdbusplus::async::task<int32_t>
    {
        co_return value * 2;
    }
};

int main()
{
    constexpr auto path = "/xyz/openbmc_project/example";

    sdbusplus::async::context ctx;
    sdbusplus::varlink::service svc{ctx, "/run/example.varlink",
                                    {.product = "example"}};

    Example obj{ctx, path};
    sdbusplus::varlink::aserver::xyz::openbmc_project::Example vobj{svc, obj,
                                                                    path};

    ctx.spawn(svc.run());
    ctx.run();
}
```

A service can also be created from an already-listening socket (ex. from
systemd socket activation) with `service(ctx, fd)`. Abstract-namespace sockets
are specified with a leading `@`.

The adaptor must be destroyed before the service. If the aserver object is
destroyed first, the adaptor unregisters itself and ends any active streams.

Non-D-Bus transports can follow aserver objects generally: every aserver
interface class has `add_observer()` / `remove_observer()`, taking a
`sdbusplus::common::<ns>::<Iface>::observer` which is notified of property
changes, signals and the destruction of the object.

## Client

```cpp
sdbusplus::varlink::client_connection conn{ctx, "/run/example.varlink"};
sdbusplus::varlink::client::xyz::openbmc_project::Example c{conn, path};

auto props = co_await c.properties();      // properties_t
co_await c.some_property(42);              // SetProperties
auto r = co_await c.do_something(21);      // Method call

co_await c.watch_properties([](auto props, std::vector<std::string> changed) {
    return true; // false stops watching (and closes the connection).
});
```

Calls on a connection are serialized, as required by Varlink; streaming calls
occupy the connection until they complete, so use a dedicated
`client_connection` for each watch. Unix fds returned by methods are owned by
the caller.

Since the generated IDL is standard Varlink, any Varlink client works too:

```sh
varlinkctl introspect /run/example.varlink xyz.openbmc-project.example
varlinkctl call /run/example.varlink \
    xyz.openbmc-project.example.GetProperties '{}'
varlinkctl call --more /run/example.varlink \
    xyz.openbmc-project.example.WatchProperties '{}'
```

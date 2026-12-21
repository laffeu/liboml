# liboml

A configuration file reader for C and C++. Split settings across files,
override individual keys, and explore the result as a tree of sections.

## Two files, one configuration

The [sample configuration](examples/sample.oml) defines a telemetry stream
for Falcon 9. Here’s the relevant part of the file.

```text
override: changes.oml

falcon_9 {
    telemetry_config {
        format = "binary"
        sampling_rate = 100
        enabled = true
    }
}
```

[changes.oml](examples/changes.oml) overrides two keys in the same section.
The third keeps its original value.

| Telemetry key | Base value | Override | Result |
| --- | --- | --- | --- |
| `format` | `binary` | `json` | **`json`** |
| `sampling_rate` | `100` | `200` | **`200`** |
| `enabled` | `true` | — | **`true`** |

### Read the sampling rate

Both programs read the same file from the repository root and print `200`.

**C** · [liboml.h](src/liboml.h)

```c
#include <liboml.h>
#include <stdio.h>

int main(void) {
    table *cfg = oml_get("examples/sample.oml");
    if (!cfg) return 1;

    const section *rocket = oml_section(cfg, "falcon_9");
    const section *telemetry = oml_nested(cfg, rocket, "telemetry_config");

    int rate;
    bool ok = oml_int(telemetry, "sampling_rate", &rate);
    if (ok) printf("%d\n", rate);

    oml_free(cfg);
    return ok ? 0 : 1;
}
```

`oml_get()` returns `NULL` on failure. The table owns its sections, entries,
and strings. They remain valid until `oml_free()`. Free the table once.

**C++** · [loml.hpp](src/loml.hpp)

```cpp
#include <loml.hpp>
#include <iostream>

int main() {
    loml::table cfg("examples/sample.oml");
    if (!cfg) return 1;

    auto telemetry = cfg.section("falcon_9").nested("telemetry_config");
    auto rate = telemetry.get<int>("sampling_rate");
    if (!rate) return 1;

    std::cout << *rate << '\n';
}
```

A `loml::section` keeps the underlying table alive. Value getters return
`std::optional`. For a boolean, `if (enabled)` checks whether a value was
read successfully. Use `enabled.value_or(false)` to test the setting itself.

## Quick start

Build a static library with the POSIX reader using CMake 3.20 or newer.
From the repository root, compile either the [C example](examples/first_config.c)
or the [C++ example](examples/first_config.cpp).

```sh
cmake -S . -B build-posix -DOML_POSIX_BUILD=ON -DBUILD_SHARED_LIBS=OFF
cmake --build build-posix

cc -Isrc examples/first_config.c build-posix/liboml.a -o build-posix/demo-c
c++ -Isrc examples/first_config.cpp build-posix/liboml.a -o build-posix/demo-cpp
```

The example programs open `sample.oml` by name. Use `examples/` as their
working directory. They print the mission list and the final telemetry settings.

## Build options

The default build creates a shared library with the platform reader.
On Linux and macOS, run these commands from the repository root to install it
under `install/`. On BSD, add `-DOML_POSIX_BUILD=ON` to the configure command.

```sh
cmake -S . -B build -DCMAKE_INSTALL_PREFIX="$PWD/install"
cmake --build build --config Release
cmake --install build --config Release
```

| CMake option | Default | Effect |
| --- | --- | --- |
| `BUILD_SHARED_LIBS` | `ON` | Set to `OFF` for a static library. |
| `OML_POSIX_BUILD` | `OFF` | Set to `ON` for sequential reads with POSIX `getline()`. |

| Platform | Reader | Requirements |
| --- | --- | --- |
| Linux | `io_uring` | `liburing` headers and library |
| macOS | Dispatch I/O | Compiler with Blocks support |
| Windows | I/O Rings | Windows SDK with `ioringapi.h` |
| POSIX, including BSD | `getline()` | Enable `OML_POSIX_BUILD` as in the quick start |

The platform readers can prefetch included files in batches and fall back to
buffered reads. On Linux, if CMake cannot find the required `liburing` files,
it attempts to fetch, build, and install the dependency during configuration.
Use the POSIX build to skip that dependency entirely.

### Use liboml in a CMake project

With this repository checked out in `vendor/liboml`, link the `oml` target
to your application. It supplies the include path for both headers.

```cmake
add_subdirectory(vendor/liboml)
target_link_libraries(my_app PRIVATE oml)
```

## OML syntax

```text
# Top-level keys belong to the root section.
name = "Mission Control"
description = `Launch operations
and telemetry`

falcon_9 {
    missions = ["Starlink", "CRS", "Crew_Dragon"]

    telemetry_config {
        format = "binary"
        sampling_rate = 100
        enabled = true
    }
}
```

- Write one assignment per line. A line whose first non-whitespace character is `#` is a comment.
- Use backticks for multiline text and square brackets for arrays of strings.
- Open a section with `name {` and put its closing brace on a separate line.
- Use `true` and `false` for boolean values.

### Combining files

| Directive | Behavior |
| --- | --- |
| `append: engines.oml, missions.oml` | Add entries. Duplicate keys or sections under the same parent cause a load failure. |
| `override: local.oml` | Reopen matching sections, replace matching keys, and add new entries. Other keys keep their values. |

Relative paths resolve from the directory of the file containing the directive.
Includes are applied in the order listed, after that file's own entries.
A directive inside a section loads entries into that section.
For example, if `vehicles.oml` defines `falcon_9`, the following makes it a
child of `fleet`.

```text
fleet {
    append: vehicles.oml
}
```

Include nesting is limited to 32 levels. A missing included file is skipped.
If your application requires specific settings, check them after loading.

## API reference

| Operation | C | C++ |
| --- | --- | --- |
| Root section | `oml_section(cfg, NULL)` | `cfg.root()` |
| Top-level section | `oml_section(cfg, name)` | `cfg.section(name)` |
| Child section | `oml_nested(cfg, s, name)` | `s.nested(name)` |
| String | `oml_value(s, key)` → `e->value` | `s.get(key)` |
| String array | `oml_value(s, key)` → `e->array` | `s.array(key)` |
| Integer | `oml_int(s, key, &n)` | `s.integer(key)` |
| Floating point | `oml_double(s, key, &x)` | `s.real(key)` |
| Boolean | `oml_bool(s, key, &flag)` | `s.boolean(key)` |

In C, assign the result of `oml_value(s, key)` to `const entry *e` and check
that `e` is non-null before accessing its fields.
A scalar uses `value`. An array uses `array`, a list of strings terminated by
a null pointer. The numeric and boolean getters return `false` if the key
is missing or conversion fails.

### List sections and keys

Given a loaded `loml::table cfg`, this loop prints each top-level section,
its keys, and the names of its immediate children.

```cpp
for (const auto& name : cfg.sections()) {
    auto s = cfg.section(name.c_str());
    std::cout << '[' << name << "]\n";
    for (const auto& key : s.keys())
        std::cout << "  " << key << '\n';
    for (const auto& child : s.sections())
        std::cout << "  [" << child << "]\n";
}
```

In C, use `oml_sections(cfg, parent, out, capacity)` and
`oml_keys(s, out, capacity)`. Pass `NULL` as the parent for top-level sections.
Pass `NULL` as `out` to count names, then supply an array of `const char *`.
With an output array, the return value is the number of names written.
Use that count to iterate. The names belong to the table.

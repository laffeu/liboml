# liboml

liboml is a C library for reading OML configuration files. It includes a
header-only C++ wrapper that links against the same library.

## Features

- Nested sections, string arrays, and multiline values
- Typed access to integers, floating-point numbers, and booleans
- Enumeration of sections and keys
- File inclusion with `append` and `override`
- Native I/O on Linux, macOS, and Windows, with an optional POSIX reader

## Requirements

- CMake 3.20 or newer
- A C compiler
- A C++ compiler with `std::optional` support for the C++ wrapper

| Platform | Default reader | Additional requirements |
| --- | --- | --- |
| Linux | `io_uring` | `liburing` headers and library |
| macOS | Dispatch I/O | Compiler with Blocks support |
| Windows | I/O Rings | Windows SDK with `ioringapi.h` |

On BSD, enable the POSIX reader. It uses `getline()` and requires no
third-party libraries.

## Building and installing

```sh
git clone https://github.com/laffeu/liboml.git
cd liboml
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=./install
cmake --build build --config Release
cmake --install build --config Release
```

This installs the library and both public headers under `install/`.
Set `CMAKE_INSTALL_PREFIX` to change the destination.

### CMake options

| Option | Default | Description |
| --- | --- | --- |
| `BUILD_SHARED_LIBS` | `ON` | Set to `OFF` to build a static library. |
| `OML_POSIX_BUILD` | `OFF` | Set to `ON` to use the POSIX reader. |

On Linux, CMake attempts to fetch, build, and install `liburing` during
configuration if it cannot find the required files. To build without
`liburing`, or to build on BSD, use the POSIX configuration.

```sh
cmake -S . -B build-posix -DOML_POSIX_BUILD=ON -DBUILD_SHARED_LIBS=OFF
cmake --build build-posix
```

### Linking

If liboml is installed in the compiler's search paths, link with `-loml`.
For a static build with the Linux native reader, add `-luring` after `-loml`.

```sh
cc main.c -loml -o app
c++ main.cpp -loml -o app
```

To build liboml as part of a CMake project, place the repository in
`vendor/liboml` and link the `oml` target.

```cmake
add_subdirectory(vendor/liboml)
target_link_libraries(my_app PRIVATE oml)
```

## Usage

Save the following as `config.oml` in the program's working directory.

```text
server {
    host = "localhost"
    port = 8080
    enabled = true
    routes = ["/", "/health"]
}
```

### C

```c
#include <liboml.h>
#include <stdio.h>

int main(void) {
    table *cfg = oml_get("config.oml");
    if (!cfg) return 1;

    const section *server = oml_section(cfg, "server");
    int port;
    bool ok = oml_int(server, "port", &port);
    if (ok) printf("%d\n", port);

    oml_free(cfg);
    return ok ? 0 : 1;
}
```

### C++

```cpp
#include <loml.hpp>
#include <iostream>

int main() {
    loml::table cfg("config.oml");
    if (!cfg) return 1;

    auto port = cfg.section("server").integer("port");
    if (!port) return 1;

    std::cout << *port << '\n';
}
```

Both programs print `8080` for the configuration above. They return a nonzero
status if the file cannot be loaded or the port is missing or invalid.

## Configuration files

Write one assignment per line. Keys outside a named section belong to the
root section. Use backticks for multiline strings and `#` for full-line comments.

- `append: extra.oml` adds entries. Duplicate keys or sections under the same parent cause a load failure.
- `override: local.oml` replaces matching values and preserves other keys, including those in nested sections.

Relative paths are resolved from the directory of the file containing the
directive. Includes are processed in order after the file's own entries.
A missing included file is skipped.

## API

| Operation | [C](src/liboml.h) | [C++](src/loml.hpp) |
| --- | --- | --- |
| Root section | `oml_section(cfg, NULL)` | `cfg.root()` |
| Named section | `oml_section(cfg, name)` | `cfg.section(name)` |
| Nested section | `oml_nested(cfg, s, name)` | `s.nested(name)` |
| Top-level sections | `oml_sections(cfg, NULL, out, n)` | `cfg.sections()` |
| Child sections | `oml_sections(cfg, s, out, n)` | `s.sections()` |
| Keys | `oml_keys(s, out, n)` | `s.keys()` |
| String | `oml_value(s, key)` → `value` | `s.get(key)` |
| String array | `oml_value(s, key)` → `array` | `s.array(key)` |
| Integer | `oml_int(s, key, &i)` | `s.integer(key)` |
| Floating point | `oml_double(s, key, &x)` | `s.real(key)` |
| Boolean | `oml_bool(s, key, &b)` | `s.boolean(key)` |

In C, check the result of `oml_value()` before accessing its fields.
The table owns its sections, entries, and strings. They remain valid until
you call `oml_free(cfg)`.

To count names with `oml_sections()` or `oml_keys()`, pass `NULL, 0` for
the last two arguments. To retrieve names, pass an array of `const char *`
and its capacity. The return value is the number of names written.

In C++, sections keep the table alive. Value getters return `std::optional`.
Use `value_or()` to supply a default for a missing or invalid value.

## Examples

The [C example](examples/first_config.c) and [C++ example](examples/first_config.cpp)
read [sample.oml](examples/sample.oml) and apply [changes.oml](examples/changes.oml).
Run them with `examples/` as the working directory.

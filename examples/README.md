# Modern SQLite Examples

Standalone consumer examples verified against an installed `modern_sqlite` prefix via both
CMake `find_package(modern_sqlite CONFIG REQUIRED)` and `pkg-config`.

## Build with CMake (`find_package`)

```sh
cmake -S examples -B build-examples -G Ninja -DCMAKE_PREFIX_PATH=/path/to/modern-sqlite-install
cmake --build build-examples
./build-examples/cpp23_embedded_quickstart
./build-examples/c11_embedded_quickstart
```

## Build the C11 Example with `pkg-config`

```sh
PREFIX=/path/to/modern-sqlite-install
export PKG_CONFIG_PATH="${PREFIX}/lib/pkgconfig"
cc -std=c11 examples/c11_embedded_quickstart.c \
  $(pkg-config --cflags --libs modern-sqlite) \
  -Wl,-rpath,"${PREFIX}/lib" \
  -o c11_quickstart
./c11_quickstart
```

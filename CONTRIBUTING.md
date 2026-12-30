# Contributing to WhiskDB

Thank you for contributing to WhiskDB!

## Prerequisites

- **Compiler:** C++23-capable `g++-14` (or recent Clang)
- **Build tools:** CMake and Ninja
- **Runtime dependency:** Wasmtime C API (`v50.0.1`, set `WASMTIME_ROOT` to the extracted archive path)

## Branch Model

- Active development targets the **`dev`** branch.
- Open pull requests against `dev` unless otherwise requested.

## Building & Testing

```bash
# Configure and build
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build --parallel

# Run test suite
ctest --test-dir build --output-on-failure
```

### Sanitizers

```bash
cmake -B build-san -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer"
cmake --build build-san --parallel
ctest --test-dir build-san --output-on-failure
```

### Formatting & Static Analysis

```bash
# Format check (uses repo .clang-format)
clang-format --dry-run --Werror <changed-files>

# Optional static analysis
clang-tidy -p build <changed-files>
```

## Pull Request Checklist

- [ ] Targets the `dev` branch.
- [ ] Builds cleanly and `ctest --test-dir build --output-on-failure` passes.
- [ ] New behavior is covered by tests.
- [ ] Changed C++ files follow `.clang-format`.
- [ ] Any Wasmtime version bump is kept in sync across `CMakeLists.txt`, `Dockerfile`, and `.github/workflows/*.yml`.

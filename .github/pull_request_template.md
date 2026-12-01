## Summary
<!-- Provide a clear, concise overview of what this pull request changes or adds. -->

## Motivation & Context
<!-- Why is this change required? What problem does it solve? -->

## Linked Issues
Closes #<N>

## Verification & Test Evidence
<!-- Provide exact command outputs or verification evidence. -->
- `./scripts/macro.sh build-debug` (0 compiler warnings)
- `./scripts/macro.sh run-tests` (all test suites passing)

```text
<!-- Paste ctest or benchmark output here -->
```

## Checklist
- [ ] Code follows WhiskDB C++23 style and naming conventions (`clang-tidy`).
- [ ] Code compiles warning-free (`-Wall -Wextra -Wpedantic`).
- [ ] All tests pass cleanly under Debug + ASAN/UBSAN via `ctest --test-dir build/debug --output-on-failure`.
- [ ] Python E2E client test passes against `./build/release/whiskdb` (`python3 clients/python/test_whiskdb_client.py`).
- [ ] Documentation updated in `docs/` (`mkdocs build --strict` passes) when behavior, protocol, config, or CLI changed.
- [ ] Version remains accurately tracked (`v0.1.0` unless cutting a release).
- [ ] PR targets `dev` and links the relevant issue(s).

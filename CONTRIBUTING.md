# Contributing

Thanks for your interest. This project is a laboratory prototype; contributions that improve
correctness, test coverage, or documentation are welcome.

## Development environment

- Windows Server 2022 x64 (validated) or Windows 10/11 (unverified).
- Visual Studio 2022 (MSVC 14.4x) with the C++20 workload, or the VS 2022 Build Tools.
- CMake ≥ 3.25.
- WinFsp 2.2 headers and import library (set `-DBEEGFS_WINFSP_INCLUDE` and
  `-DBEEGFS_WINFSP_LIBRARY`; `-DBEEGFS_BUILD_WINFSP=OFF` builds core libs and tests without it).
- Python 3.12 for the integration scripts.

## Build and test

```bat
cmake --preset windows-tests
cmake --build --preset windows-tests
ctest --preset windows-tests --output-on-failure
```

Unit tests must pass before a pull request is reviewed. Integration tests require a live BeeGFS
server; describe what you ran and the server version. Do not point destructive tests at data you
cannot lose.

## Code style

- C++20, MSVC `/W4 /permissive- /utf-8`.
- Keep the layer boundaries: the WinFsp adapter holds no BeeGFS protocol logic, and all error
  translation goes through the central mapping layer.
- Do not add global I/O locks, unbounded queues, or blocking network I/O on dispatcher workers.
- Hand-write BeeMsg codecs against the pinned C++/Go/Rust definitions; do not generate them.
- New non-trivial logic needs a unit test. Mocks are for unit tests only; integration tests use
  a real server.

## Pull requests

1. One logical change per pull request.
2. Include tests and update the relevant `docs/` file.
3. Run the unit suite and report the actual result; do not claim tests you did not run.
4. Do not commit build output, binaries, secrets, real server addresses, or personal paths.

Commit messages: a short imperative subject line, then a body explaining the why. Keep the
history readable.

## Reporting security issues

See [SECURITY.md](SECURITY.md). Never file a vulnerability as a public issue.

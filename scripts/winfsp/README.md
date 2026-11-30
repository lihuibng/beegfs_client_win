# Self-built WinFsp runtime

Built from `3rd/winfsp` (tag `v2.2`) in `build/winfsp-src` with VS 2022 Build Tools,
WDK 10.0.26100.6584 and the WDK VS "Windows Driver Kit" component.

Artifacts are staged in `runtime/winfsp/` (stable install path); the build tree output remains
in `build/winfsp-src/build/VStudio/...`. The full provenance and hashes are recorded in
`docs/artifacts/WINFSP_BUILD_RECORD.md`:

- `winfsp-x64.dll` — user-mode runtime, built from source
- `winfsp-x64.sys` — kernel driver, built from source and signed by the WDK test cert
- `winfsp-x64.cer` — the WDK test certificate (`WDKTestCert <build-user>`)
- `driver-x64.inf` — minimal driver INF (service creation is done by `regsvr32`)
- `memfs-x64.exe`, `winfsp-tests-x64.exe`, `fsbench-x64.exe`
- `launcher-x64.exe`, `launchctl-x64.exe`, `fsptool-x64.exe`

The DLL creates the kernel service in `DllRegisterServer` (`FspFsctlRegister`) and points it at
the `.sys` in the same directory; the service name is `WinFsp`.

## Reboot procedure (completed 2026-11-19)

Steps 1–3 below are done on this machine: testsigning is `Yes`, the certificate is trusted, and
`sc query WinFsp` reports STATE 4 RUNNING. The smoke test (MEMFS on `X:`, write/read/list,
`winfsp-tests --external --resilient` 78/78) passed on 2026-11-19. Keep the procedure for
rebuilds/reinstalls.

1. Run as Administrator:
   ```
   scripts\winfsp\enable-testsigning.bat
   ```
   This trusts the test certificate and runs `bcdedit /set testsigning on`. It has no effect
   until the machine reboots. Secure Boot is currently off, so testsigning is permitted.
2. Reboot.
3. Run as Administrator:
   ```
   scripts\winfsp\install-runtime.bat
   ```
   This runs `regsvr32 /s winfsp-x64.dll` and starts the `WinFsp` service. Check with
   `sc query WinFsp`.
4. Smoke test:
   ```
   cd runtime\winfsp
   rem In one console:
   memfs-x64.exe -m X:
   rem In another:
   echo hello > X:\hello.txt
   type X:\hello.txt
   winfsp-tests-x64.exe --external --resilient
   ```
   `winfsp-tests` is destructive to the mounted drive; use a disposable test drive only.

To undo: `bcdedit /set testsigning off` and reboot; optionally remove the certificate from
LocalMachine Root and TrustedPublisher with `certutil -delstore`.

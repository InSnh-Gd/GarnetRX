# `src/garnet-ctl` structure

`src/garnet-ctl` provides the versioned C control ABI (`GarnetControlABI.h`), the `libgarnetctl.dylib` client library, and the `SMAppService` privileged XPC LaunchDaemon (`garnet-ctl-helper`).

| File | Responsibility |
| --- | --- |
| `include/GarnetControlABI.h` | Versioned C ABI (`GARNET_CTL_ABI_MAJOR`/`MINOR`), size-prefixed structs, unprivileged `'GRTM'` read APIs, and XPC write APIs |
| `src/garnet_ctl_pure.h` | Host-testable XPC op validation, OD V2 wire encode/decode, root-owned allowlist parser, peer authorization, and token-bucket rate limiter |
| `src/garnet_ctl.c` | `libgarnetctl.dylib` implementation (direct `'GRTM'` IOKit reads + `org.garnet.ctl-helper` Mach XPC writes) |
| `src/garnet_ctl_daemon.m` | Privileged LaunchDaemon verifying XPC peer `audit_token_t` code signatures (`SecCodeCreateWithXPCMessage`) and allowlist before forwarding validated writes to type-0 `GarnetUserClient` |
| `LaunchDaemons/org.garnet.ctl-helper.plist` | `SMAppService.daemon(plistName:)` plist (`BundleProgram` + `MachServices`) |
| `tests/garnet_ctl_pure_test.cpp` | Linux/macOS host ASan+UBSan tests for wire encode/decode, allowlist parsing/safety, peer auth, and rate limiting |

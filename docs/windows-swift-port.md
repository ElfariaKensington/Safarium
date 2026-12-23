# Windows Swift integration

The Windows shell uses LiquidGlassCPP and the existing CEF bootstrap. The Swift
URL input normalizer and compact tab width calculations are shared with the macOS shell. Other AppKit views and
controllers have not yet been ported to Swift on Windows.

## Build the experimental bridge

On Windows, use a Swift toolchain matching the target architecture and a
Visual Studio developer environment. Reuse the existing Windows CEF distribution
and matching libraries, along with the LiquidGlassCPP checkout.

```powershell
cmake -S SafariumCPP -B build-win -A x64 `
  -DSAFARIUM_CEF_ROOT="$env:CEF_ROOT" `
  -DSAFARIUM_LIQUIDGLASS_DIR="$env:LIQUIDGLASS_ROOT" `
  -DSAFARIUM_SWIFT_BRIDGE=ON
cmake --build build-win --config Release --target SafariumCPP
```

Add the existing project's vcpkg toolchain options if required for SQLite.
For ARM64, use the ARM64 compiler and CEF distribution and select `-A ARM64`.

The build copies `SafariumSwift.dll` beside the CEF bootstrap. Set
`SAFARIUM_SWIFT_RUNTIME_DIR` to the matching Swift runtime's DLL directory
to copy its DLLs into the output. If needed, set `SAFARIUM_SWIFTC` to the
compiler path and `SAFARIUM_SWIFT_LIBRARY_DIR` to the Swift import libraries.
The existing packaging workflow does not yet include them. The
shell falls back to its C++ resolver if the bridge cannot load. Check stderr
for a bridge load error before testing.

## Verification

The standalone bridge tests can be compiled on a host with Swift

```sh
swiftc SafariShell/Sources/Safarium/Engine/URLInputNormalizer.swift \
  SafariShell/Sources/Safarium/Engine/CompactTabMetrics.swift \
  SafariShell/Sources/Safarium/Engine/BrowserSearchEngine.swift \
  SafariumCPP/swift/WindowsURLBridge.swift \
  SafariumCPP/swift/tests/URLBridgeTests.swift -o /tmp/url-bridge-tests
/tmp/url-bridge-tests
```

The macOS regression suite is available with
`swift test --package-path SafariShell --filter URLInputNormalizerTests`.
A native Windows build and interactive CEF/LiquidGlass test remain necessary
to verify DLL loading, rendering and navigation on Windows.

## Windows verification

Swift 6.4.4 on Windows ARM64 compiled the bridge DLL and standalone tests.
The tests passed in the Windows VM. The resulting ARM64 DLL and test executable
are in the local ignored build directory under `build/windows-swift-arm64`.

The VM has a developer environment script at `C:\SafariumTools\swift-env.cmd`.
It initializes Visual Studio ARM64 tools and sets Swift runtime and library
paths. Swift SDK module maps were copied into the Windows SDK and MSVC include
directories during setup. Reapply them after an SDK upgrade using the VM's
`setup-modulemaps.cmd` script.

The ARM64 browser was built with CEF, LiquidGlassCPP and the Swift bridge.
An isolated Windows smoke test loaded a local page, executed JavaScript and
confirmed that the Swift DLL was loaded. The packaged build is available as
`build/Safarium-windows-arm64.zip`. It includes Swift and MSVC runtime DLLs.
The native shell still hosts the LiquidGlass controls in C++. Only URL
handling and compact tab metrics currently share their Swift implementation.

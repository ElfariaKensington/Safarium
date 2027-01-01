# macOS stock Safari icon (C++ app)

The C++ macOS build stages the stock Safari icon from the locally installed
Safari application, including the named layer stack and its associated
rendering assets. This uses macOS's asset catalog tool rather than extracting
or rasterizing individual images. Only the icon-related renditions are
included, with their metadata checked after filtering; the full Safari
asset catalog is never copied. The OS version on the build machine determines
the source artwork. The CI macOS runner currently uses macOS 27.

When the stock icon preference is on (the default for new macOS profiles),
the bundle includes the native catalog as `Assets.car` and sets
`CFBundleIconName` to the source icon name. The OS can choose the Default,
Dark, Clear Light/Dark, and Tinted Light/Dark appearances instead of getting a
flattened image from the app. The original `.icns` is only a legacy fallback.
Turning the preference off restores the Safarium icon. Existing explicit
preferences are preserved.

The build uses the Safari bundle on the Mac. To select another local Safari
bundle (for example a different OS version), set
`SAFARIUM_STOCK_SAFARI_BUNDLE=/path/to/Safari.app` before building.
If a native catalog is unavailable, packaging falls back to the legacy icon.
The runtime does not override a native stock icon with its own Dock tile.
After changing the preference on a distributed bundle without a usable
signing identity, rebuilding with that preference may be necessary.

The macOS CI test checks that all selected icon renditions survive extraction
and that the bundle metadata switches correctly in both directions.
To verify the actual visual appearance, open the built app on macOS 27 and
switch the system icon style between Default, Dark, Clear and Tinted in
System Settings.

# Safarium C++ AI credential storage on macOS

On macOS 15 and later the browser uses an app-group container rather than
Login Keychain. Only the main C++ browser is entitled to the credentials
group, identified as `<Apple signing team ID>.com.safarium.browser.credentials`.
The build derives the team ID from its existing signing identity; this
macOS-specific group format needs no provisioning profile. A stable signing
team is needed across upgrades. macOS can require an access prompt for
non-notarized apps; ad-hoc applications and older macOS versions cannot use
this protected store. API-key authentication fails closed in that case;
CLI-backed providers do not require the credential file.

The browser asks FileManager for the signed group's container URL and creates
a private `Credentials` subdirectory. Saved keys are not included inside the
ordinary browser profile; overrides get separate credential files based on
their profile paths. The files are created with mode 0600 before writing;
temporary files are renamed into place and a lock serializes changes.
When no protected file exists, the previous profile JSON is migrated and
removed only after the protected write succeeds. No Login Keychain items are
read or migrated; users of Keychain-only builds must re-enter their keys.

Windows Credential Manager and Linux libsecret behavior are unchanged.
Unbundled macOS headless tests can use an isolated, explicitly provided
disposable profile. The normal browser never falls back to profile storage.

For release verification on macOS 15+, run the signed application using a
disposable profile and dummy credential. Verify that the group entitlement
is present on the main app (not helpers), save and reopen the dummy credential,
and confirm the previous JSON is removed and does not reappear after deletion.
Confirm the ordinary profile can be exported without the credential JSON.
For a notarized app, verify no access prompt appears.

Apple documentation: [Accessing app group containers](https://developer.apple.com/documentation/xcode/accessing-app-group-containers).

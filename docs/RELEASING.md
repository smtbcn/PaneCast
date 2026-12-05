# Releasing PaneCast

> English original. Türkçe: [RELEASING.tr.md](RELEASING.tr.md)

Release artifacts are built and signed **locally by the maintainer**. Nothing here runs in CI
and no signing material is ever committed (`dist/`, `*.jks`, `*.keystore`, `*.p12`,
`receiver/keystore.properties`, `scripts/*.local.*` are gitignored).

Artifacts for version `X.Y.Z` (single source of truth: the `VERSION` file at the repo root,
read by gradle and by the macOS scripts):

| File | Where it goes |
|---|---|
| `dist/PaneCast-X.Y.Z-macOS.dmg` and `.zip` | GitHub Release |
| `dist/PaneCast-Receiver-X.Y.Z.apk` | GitHub Release |
| `dist/SHA256SUMS.txt`, `dist/RELEASE_NOTES.md` | GitHub Release |
| `artifacts/play/PaneCast-Receiver-X.Y.Z.aab` | Google Play only (never attach to GitHub) |

Android `versionCode` is derived from `VERSION` as `major*10000 + minor*100 + patch`
(0.1.0 is 100). It must increase with every Play upload.

## One-time setup (the maintainer runs these)

Requirements: Xcode (command line tools + full app), JDK 17, Gradle 8.14, Android SDK with
build-tools, [GitHub CLI](https://cli.github.com), an Apple Developer Program membership.

### 1. Android upload keystore

Keep the keystore **outside the repository** and back it up (password manager + offline copy).
Losing it means you cannot update the GitHub APK line.

```bash
mkdir -p ~/.panecast
keytool -genkeypair -v -keystore ~/.panecast/upload.jks \
  -alias panecast -keyalg RSA -keysize 4096 -validity 10000
```

Create `receiver/keystore.properties` (gitignored):

```properties
storeFile=/absolute/path/to/upload.jks
storePassword=<store password>
keyAlias=panecast
keyPassword=<key password>
```

Alternatively export `PANECAST_KEYSTORE`, `PANECAST_KEYSTORE_PASSWORD`, `PANECAST_KEY_ALIAS`,
`PANECAST_KEY_PASSWORD`. Without either, `assembleRelease` produces an **unsigned** APK with a
warning (it never falls back to the debug key) and `scripts/release-android.sh` refuses to run.

### 2. macOS Developer ID and notarization

1. In your Apple Developer account create a **Developer ID Application** certificate and install it in the login keychain.
   Check: `security find-identity -v -p codesigning | grep "Developer ID Application"`.
2. Store notarization credentials once (app-specific password from your Apple ID account page):

   ```bash
   xcrun notarytool store-credentials "panecast-notary" \
     --apple-id "<apple-id>" --team-id "<team-id>" --password "<app-specific-password>"
   ```
3. Copy `scripts/signing.local.sh.example` to `scripts/signing.local.sh` and fill in
   `RELEASE_IDENTITY` (certificate name or SHA-1 hash from step 1) and
   `NOTARY_PROFILE="panecast-notary"`. Without `NOTARY_PROFILE`, `release-macos.sh` still
   produces a signed build but prints a loud warning: it is **not notarized**, do not publish it.

## Release checklist

1. Set the new version in `VERSION` (e.g. `0.1.0`). Write the "What's new" text into a file (used as
   `RELEASE_CHANGES_FILE` below) **and its Turkish counterpart into the sibling file**
   (`whats-new-<version>.tr.md`, used as `RELEASE_CHANGES_TR_FILE`). The release notes are bilingual: a
   release published without the Turkish file carries an empty "Neler yeni" section, and the script warns.
2. Clean checks:
   ```bash
   python3 scripts/scrub-personal-data.py --check --worktree
   (cd src/sender-macos && swift test)
   (cd receiver && gradle assembleDebug) && scripts/test-receiver-reorder.sh
   ```
   The audit also reads **commit metadata**: `--check --worktree` rejects a repo whose
   `git config user.email` resolves to a forbidden identity (a work machine often inherits the
   employer address), and `--check --all-history` scans every reachable commit's author and
   committer e-mail. Allowed public values are listed as `+value` lines in
   `scripts/privacy-patterns.local.txt` (gitignored); offending values are never printed.
   Set the repo-local identity **before the first commit** — rewriting history afterwards is
   expensive, and a pushed employer address cannot be taken back.
3. Build everything:
   ```bash
   RELEASE_CHANGES_FILE=path/to/whats-new.md \
   RELEASE_CHANGES_TR_FILE=path/to/whats-new.tr.md ./scripts/release-all.sh
   ```
   This runs `release-macos.sh` (universal arm64 + x86_64, hardened runtime, notarize, staple,
   dmg + zip) and `release-android.sh` (signed APK + AAB, `apksigner verify`), then writes
   `dist/SHA256SUMS.txt` and `dist/RELEASE_NOTES.md` from `docs/release-notes-template.md`.
4. Verify by hand before publishing:
   - `xcrun stapler validate dist/PaneCast-X.Y.Z-macOS.dmg`
   - `spctl -a -vv -t exec` on the app from the mounted dmg (expect "accepted", source "Notarized Developer ID")
   - `lipo -archs` on the app binary (expect `x86_64 arm64`)
   - Install the APK on a real Android TV and run a pairing + cast session; do a Mac cast with audio.
   - `dist/RELEASE_NOTES.md` says "notarized and stapled" for macOS; if it says "not notarized", fix the setup and rebuild.
5. Commit the version bump, tag, and push (maintainer action). Use a **lightweight** tag: the pre-push
   privacy audit reads every history object, and an annotated tag object carries its own tagger name and
   e-mail, so `git tag -a` gets the release rejected by this repository's own check.
   ```bash
   git tag v0.1.0
   git push origin main v0.1.0
   ```
6. Create the GitHub Release (maintainer action; add `--draft` to review first):
   ```bash
   gh release create v0.1.0 dist/* --title "PaneCast 0.1.0" --notes-file dist/RELEASE_NOTES.md
   ```
7. After publishing, download the assets from the release page and check them against `SHA256SUMS.txt`.

## Google Play (Android TV)

The AAB is `artifacts/play/PaneCast-Receiver-X.Y.Z.aab` and is never attached to a GitHub release: the
GitHub APK and the Play APK are signed with different certificates (see below).

### One-time Console setup

1. **Create the app** in Play Console for package `app.panecast.receiver` (default language, title,
   free, app, target audience). The package name never changes afterwards.
2. **Play App Signing:** keep the Google-generated app-signing key. Our own keystore stays the *upload*
   key only, so a leaked repository-adjacent key cannot produce Play-signed installs.
3. **Service account for the API:** Google Cloud → IAM → service account → JSON key → save as
   `secrets/play-service-account.json` (gitignored, never committed). Then invite that e-mail address in
   Play Console → Users and access permissions with "App releases: manage releases and testing tracks".
4. **App content:** privacy policy URL, content rating questionnaire, Data safety form (PaneCast collects
   nothing: no account, no cloud, no telemetry), ads = none. The policy text is `docs/PRIVACY.md`, served
   by this repository's GitHub Pages site.
5. **Testing tracks:** a closed-testing tester list cannot be created through the API; add your own e-mail
   in Console → Testing → Closed testing first.

### Uploading

```bash
./scripts/release-all.sh                                   # rebuilds the AAB
./scripts/release-play.sh --selftest                       # offline proof of the JWT signing chain
PLAY_TRACK=closed ./scripts/release-play.sh                # upload → track → validate, nothing released
PLAY_TRACK=closed PLAY_COMMIT=1 ./scripts/release-play.sh  # the approved step: commit the release
```

The script prints the local SHA-256 of the AAB and compares it with the digest Play reports back after
the upload, so a truncated or wrong build is caught before anything is published. Tokens and keys are
never printed. If `validate` fails, the edit is rolled back and Play's own message names the missing
Console answer.

### Notes that matter

- Play for TV needs the AAB, a **leanback launcher activity** and the `android.software.leanback` feature
  (both declared in the manifest). A 1280x720 store banner and TV screenshots are required for a
  production listing; testing tracks can be released without store graphics.
- **Target API level:** the receiver declares `targetSdk = 34` (raised for the Android TV Play minimum in
  0.2.0). Re-check the current Play rule before each upload; going to 35+ means re-testing on a real TV,
  because the receiver hardware here runs API 30. GitHub APKs are unaffected.
- `versionCode` is derived from `VERSION` (`major*10000 + minor*100 + patch`), so 0.2.0 is 200. It must
  strictly increase with every Play upload.

### GitHub APK vs Play build: signing keys differ

- The GitHub APK is signed with our release keystore; the APK Play serves is signed with the
  Google-generated app-signing key.
- Android refuses to update an app whose signing certificate differs, so nobody can move between the two
  channels by updating: uninstall first, which also clears the stored pairing. Say so in the listing.
- Uploading our keystore as the Play app-signing key would unify both channels, but it puts a
  repository-adjacent key into the Play signing path; that trade-off was rejected for this app.


## Windows driver package

The driver is NOT in the main Windows zip. It ships as a separate, clearly warned package,
`dist/PaneCast-X.Y.Z-Windows-VirtualDisplay-TestSigned.zip`. The driver is built by
`scripts/build-driver.ps1`; run it before `scripts/release-windows.ps1`.

- **Inputs:** the MSVC Build Tools and the WDK and SDK NuGet packages
  (`Microsoft.Windows.WDK.x64`, `Microsoft.Windows.SDK.CPP`, `Microsoft.Windows.SDK.CPP.x64`,
  version 10.0.28000.x) unpacked under `%USERPROFILE%\panecast-wdk\pkgs` (override with `-PkgRoot`).
  No installed WDK and no administrator rights are needed.
- **Output:** `%USERPROFILE%\panecast-build\driver\package` with `PaneCastDisplay.dll`, `.inf`, `.cat`
  and `PaneCastTestSigning.cer`. The script stamps `VERSION` into the INF, signs the DLL and the
  catalog with a self-made test certificate (current user's store) and runs `Inf2Cat`. The DLL is
  linked with `/PDBALTPATH:PaneCastDisplay.pdb`, so it carries no absolute path of the build PC.
- **Package contents:** `driver/` (the four files above), `winCore.exe`, `install-display.ps1`,
  `install-display.cmd` and `README.txt` (Turkish and English; says exactly what installing does).
  The last two come from `scripts/windows-driver-package/`. If the driver output is missing,
  `release-windows.ps1` warns and builds only the main zip.
- **Release-time privacy scan:** after zipping, `release-windows.ps1` opens both zips and searches every
  file and file name for the builder's `$env:USERNAME`, `$env:USERPROFILE` and `$env:COMPUTERNAME`
  (ASCII, UTF-8, ANSI and UTF-16LE, case-insensitive). On a hit it prints file and kind (not the value),
  deletes both zips and fails. It also warns about any other `X:\Users\<name>\` pattern; check those by hand.
- **Signing status and what to tell users:** the test signature only loads with Windows test signing on
  (`bcdedit /set testsigning on`, Secure Boot off), and the driver needs Windows 11 (UMDF 2.33;
  `install-display.ps1` refuses older builds). Installing adds a self-signed certificate (Code Signing
  usage only) to the machine's Trusted Root and Trusted Publishers stores. The release notes must say
  all of that, give the exact command `powershell -ExecutionPolicy Bypass -File .\install-display.ps1`
  (or `Unblock-File` first), and the uninstall steps: `... -Uninstall` (removes the device, the driver
  package via `pnputil /delete-driver`, both certificates and `%ProgramData%\PaneCast`), then
  `bcdedit /set testsigning off` and a restart. Do not call the install clean. A production signature
  needs an EV certificate and Microsoft attestation signing.

## Windows artifact

First shipped in 0.2.15. `scripts/release-windows.ps1` builds two zips and adds both to
`dist/SHA256SUMS.txt`:

- `dist/PaneCast-X.Y.Z-Windows.zip`: `PaneCast.exe` only, no driver (TV screen mode uses the monitor picker).
- `dist/PaneCast-X.Y.Z-Windows-VirtualDisplay-TestSigned.zip`: the optional driver package above.

The `.exe` files are unsigned (SmartScreen and antivirus may warn); say so in the release notes. Both
zips must pass the privacy scan above before anything is uploaded.

## Not covered

- Automatic updates: none (no update framework, no telemetry).

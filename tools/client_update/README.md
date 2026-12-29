# Q2PRO-X client updates for Windows x64

The client checks the latest published stable GitHub Release in [Quake-Journey/Q2PRO-X-Updates](https://github.com/Quake-Journey/Q2PRO-X-Updates). The menu uses the Q2PRO-X interface language. Automatic updates are off by default.

## Concurrent checks in 1.6.2 HF3

One writer per installation downloads and applies an update. Opening the menu during an automatic update shows the current download, including its version, progress and release notes. The window asks the player to close the game when the package is ready. A second manual check brings the original window back. The lock file can remain on disk when idle. Its open handle identifies the current writer. With a legacy writer the window displays a generic busy message.

The new interface becomes available after installing HF3. An earlier client uses its own updater for that first installation.

## Preparing a release

Use a tag such as `v1.6.1-hf4`. The client compares the three numeric version components and the numeric hotfix number. Publish these three assets on the same release.

- `changes-ru.txt` contains the Russian changes in UTF-8.
- `changes-en.txt` contains the English changes in UTF-8.
- `q2pro-x-win64-update.zip` contains the cumulative Windows x64 changes since 1.6.1 HF3. Use paths relative to the installation directory, with forward slashes and without directory entries. Include the new `Q2PRO-X.exe`. The accepted runtime files are listed in `Install.cs`. Keep release notes and the operator's packaging manifest outside this ZIP.

Check both languages, the upgrade from the oldest supported client, and the upgrade from the previous release before marking a release as latest. Drafts and prereleases do not enter this channel. The updater verifies each asset against the size and SHA-256 digest returned by GitHub. [GitHub release asset metadata](https://docs.github.com/en/rest/releases/assets#get-a-release-asset)

## Running locally

Build with `tools/client_update/build.ps1 -Output <absolute-exe-path>`. Run `tools/client_update/check.ps1 -Out <fresh-directory>` to exercise installation and interruption recovery with disposable files. The client launches `baseq2/q2pro-x/utils/Q2PRO-X-Update.exe` from its installation. Use that same relative path when including a new updater in a release ZIP. Installation requires write access to the game directory and waits for clients using that installation to exit. If installation fails, the transaction restores the prior files. A pending transaction is detected at startup even when auto-update is off.

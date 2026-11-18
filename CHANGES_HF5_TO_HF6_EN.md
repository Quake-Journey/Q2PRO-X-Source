Q2PRO-X 1.6 HF6 by ly
Changes since 1.6 HF5

- Improved remote player movement smoothing on connections running above 10 Hz. The client now accounts for longer intervals between position changes and adjusts the buffer for each player independently; one player's infrequent updates do not increase the delay for everyone else.
- Movement resumes with a short smoothed transition after long gaps in updates. The presentation clock no longer spends extended periods catching up with accumulated position history. Gaps longer than the selected buffer can still cause stops.
- The same smoothing also applies when spectating from another player's point of view.
- Online game settings → Server update rate → Player smoothing now includes a delay limit from 100 to 1000 ms, with a default of 250 ms. The setting applies immediately and is shared across mods. It caps the adaptive buffer rather than adding a fixed delay to every player; raising it covers longer gaps but displays older target positions and does not change server hit detection.
- Added Russian and English setting descriptions in the console, Cvar Browser and menus, together with smoothing diagnostics for investigating stutter. Diagnostics are off by default, and enabling them lasts only until the client is closed.
- Added lossless and high-quality JPEG XL, 10-bit and 12-bit AVIF PQ, and Ultra HDR JPEG for HDR screenshots. Choose a format under “HDR Settings → HDR Screenshots”. JXR is the default.
- The `screenshothdr all` command saves the same HDR frame in all six formats and reports each file’s size and write time.
- The modern OpenTDM-X, OpenTDM, and OpenFFA HUD has separate backgrounds for the followed player’s name in live play and in demos. The background defaults to on in live play and off in demos.
- Local item timers freeze when DM2 or MVD2 playback is paused and resume when playback continues.

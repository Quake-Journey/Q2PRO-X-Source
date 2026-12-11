Q2PRO-X 1.6.1 → 1.6.1 HF4

HF4
- Enable peripheral blur while zooming in Settings → Controls and weapons → Mouse and zoom, or in the zoom crosshair editor. The effect is off by default.
- Adjust the clear radius and blur strength independently. The clear area follows the crosshair and accounts for its size and offset. Opponents inside it, the reticle and the HUD stay sharp. The blur fades as you release zoom. Maximum responsiveness disables the effect.

HF3
- The normal and zoom crosshairs now have separate editors. Keep the standard crosshair, choose one of six presets, or build your own from lines, a dot and a ring. Adjust the size, line width (0.1 to 5 in steps of 0.1), length, gap, outline and color. The editors link to each other. Both drawn and textured crosshairs have smoother edges.
- Both editors now offer a reaction to opponents. The more of the crosshair overlaps a visible enemy hitbox, the more it shakes. Set the intensity from 0 to 8. Color inversion can be enabled separately. Each part of the crosshair inverts the visible model pixel beneath it, including on models with different colors for each body part. Both effects are off by default.
- Q2PRO-X updates are now available in Settings. You can check for a new version manually and read the changes in the menu language. Automatic updates are off by default. When enabled, the client checks at startup, downloads the update, verifies its checksum and installs it after you exit the game. An interrupted installation can be recovered.
- Online music now plays through to the end of each track. Voice chat limits queued audio when playback stalls. A late audio packet from someone who has left no longer brings them back into the chat. The client now shuts down cleanly during a voice server connection attempt.
- Fixed OpenGL state restoration after rendering rain and when switching model buffers. OpenGL errors at startup are now handled even before the renderer settings have loaded.
- Fixed OpenTDM-X installation recovery and rollback, and issues with multiple clients sharing a directory and presets. Session results are linked to the package version used for that session. Fixed map lookup in the correct mod directories and archives, and how the client waits for the local server to respond.
- On Windows, disabling input with in_enable 0 now releases held mouse buttons. Geometry settings, network data and music service responses now have range checks for numeric values.
- The sv writeip command and the single-player diagnostic log now use the player's game directory. If sv writeip cannot finish writing, the previous IP list is kept. OpenAL now respects the user directory and a configuration path set through ALSOFT_CONF.

HF2
- The starting map, map rotation and per-map bot styles in Play with bots now follow the map list and order supplied by the installed version of OpenTDM-X.
- OpenTDM-X can use maps from your Quake II installation, including maps in PAK files. Beta 16 Preview 5 r2 uses this for q2dm1. The local server can start on the verified map or switch to it during play.
- If the selected map is missing, differs from the expected BSP or is no longer supported by the mod, the menu explains why before starting the server. The session rotation skips maps retired by the mod and retail maps whose matching BSP is unavailable. Your saved rotation is kept for when a map becomes available again.

HF1
- On Windows, with Num Lock on, keypad digits go into the selected field, including Frag limit when creating a server. With Num Lock off, the keypad arrows, Home, End and Delete work as navigation and editing keys. Client browsers and editors now respect Num Lock. Typing in the demo browser, server browser or game statistics no longer changes text in the menu underneath.

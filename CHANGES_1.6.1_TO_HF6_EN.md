Q2PRO-X 1.6.1 → 1.6.1 HF6

HF6
MVD2 playback

- You can open the scoreboard from the start of a match, even if the server saved no scoreboard in the recording. The client shows names and current scores until a full scoreboard becomes available. Seeking back restores the score at the selected point in the match.
- The camera list and player switching now skip spectators. In a duel, you can switch directly between the two players.
- Scoreboard and player switching keys work with the demo controls open and while paused, including F, Alt and Ctrl when bound to these actions. Each press switches players once. Space still toggles pause.

Arena HUD and item timers

- MVD2 playback tracks each player's weapons and ammo separately. In OpenTDM and OpenTDM-X, the HUD accounts for repeated pickups, shared ammo, respawns and seeking. A dash indicates an unknown ammo count.
- The Arena HUD now groups the player name, score and match clock together. Duplicate labels have been removed, and pickup messages stay clear of the crosshair.
- The Arena HUD, scoreboard and item timers make room for the demo controls. Timers move out of the way without changing their saved positions.
- Seeking in either direction in MVD2 and DM2 clears manual and automatic item timers. The next pickup starts a new countdown. Timers stop when playback is paused and follow playback speed when you change timescale.

HF5
HUD and interface

- Online play setup now has a HUD, weapons & controls page with shortcuts to panels, timers, crosshairs, mouse settings and effects.
- The new Arena HUD shows health, armor, available weapons and ammo. Sort weapons by slot or pickup order, with the blaster always first. Warmup loadouts account for the weapons available in OpenTDM and OpenTDM-X.
- Adjust the Arena HUD width, scale, icon and number sizes, fonts, colors and opacity, or use the current color theme. Custom draw lines have separate font settings and retain their colors and positions.
- Added a speed graph with takeoff and landing markers, health and armor bars, three HUD layouts and a drag-and-drop editor. Panels stay visible while you adjust them in the menu.
- The Arena HUD shows the match clock and state, the player being followed or Free camera. Pickup messages adjust to the panels. The selected HUD stays on screen after death.
- Pick a setting on screen now recognizes the new panels, LagHax, the latency display and mod scores. Selecting a model or pickup icon opens Visibility & highlights.
- Menu animations now have a separate combined opacity setting for backgrounds and effects while a map is loaded.

Graphics and effects

- Added ten world styles — Pencil, Facets, Blueprint, Comic, Contours, Plaster, Engraving, Stained glass, Ink wash and Ledges. Bind a key to compare them with the original surfaces.
- Added contact shadows where surfaces meet and automatic HDR exposure adjustment when moving between bright and dark areas. Shadow strength and adaptation speed are adjustable.
- Pickups can appear as icons at all distances or beyond a chosen distance. Adjust overall and per-category size, opacity and smoothing. Icons support highlights and animations, preserve relative item sizes and respect map occlusion.
- Weapon effects adds three rocket trail styles and six rail trail styles with live previews. Customize smoke, fire, glow, spirals, colors and impact effects. The new visuals work with weapon prediction.
- Bullet and pellet impact smoke can be disabled under Standard particles → Weapons and trails. Contact effects now have a separate on/off switch. Clearing existing marks remains a separate action.

Practice, demos and fixes

- Local practice supports a start, finish and up to eight checkpoints. Track your time, gain or loss against your personal best and exit speed.
- Recorded duels now have a match summary. Select a streak of two or more frags to start playback two seconds before it begins.
- Fixed a crash when switching mods, configuration backup rotation failures and incorrect rendering of translucent effects after a mod change.
- Zoom settings are grouped in a dedicated submenu. Removed duplicate menu links and updated tooltips, shortcuts, console help and the Cvar Browser in English and Russian.
- The new HUD modes and visual effects are off by default.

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

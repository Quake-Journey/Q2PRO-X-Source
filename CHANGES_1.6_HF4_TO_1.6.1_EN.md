Q2PRO-X 1.6.1 by ly
Changes since 1.6 HF4

Player smoothing

- Improved remote player movement smoothing on connections running above 10 Hz. The client now accounts for longer intervals between position changes and adjusts the buffer for each player independently; one player's infrequent updates do not increase the delay for everyone else.
- Movement resumes with a short smoothed transition after long gaps in updates. The presentation clock no longer spends extended periods catching up with accumulated position history. Gaps longer than the selected buffer can still cause stops.
- The same smoothing also applies when spectating from another player's point of view.
- Online game settings → Server update rate → Player smoothing now includes a delay limit from 100 to 1000 ms, with a default of 250 ms. The setting applies immediately and is shared across mods. It caps the adaptive buffer rather than adding a fixed delay to every player; raising it covers longer gaps but displays older target positions and does not change server hit detection.
- Added Russian and English setting descriptions in the console, Cvar Browser and menus, together with smoothing diagnostics for investigating stutter. Diagnostics are off by default, and enabling them lasts only until the client is closed.

Mod interface and other changes

- Online game settings now include a Mod settings section with configuration profiles, the mod command overlay and new Mod menu profiles. The section is available in both the full and simplified client menus.
- OpenFFA, OpenTDM and OpenTDM-X now have an optional modern appearance for server menus, HUD elements and scoreboards. Each mod has its own switch; all three are off by default, preserving the server's original appearance.
- Menus opened with inven can appear in a compact window over the game, using the Q2PRO-X menu style and opacity. The server still determines their contents, available options and actions.
- Modern mod menus support the mouse, scroll wheel and keyboard. Esc and the right mouse button return from a submenu to its parent and restore the selected item; at the root, they close the window.
- Mod menu windows can be dragged by their title. Each mod's position is saved globally. If the window no longer fits after a resolution, scale or font change, it returns to the center; a setting also lets you center it manually.
- Each mod has separate scale controls for its menu and for its HUD with scoreboard. HUD scaling leaves the crosshair, console and client overlays unchanged.
- Scoreboards and HUD text can inherit the menu font and current interface theme colors or use their own settings. Built-in fonts, Windows fonts and TTF/OTF files are supported. Changes take effect immediately; custom values are retained when inheritance is toggled.
- Known server menu items now have Russian translations and explanatory tooltips. Russian tooltips also show the original item name; player names are not translated.
- Modern tables use separate columns for match scores, previous results, High Scores, warmup and spectators. Server values, player names, ready status, ping, dates and record markers are preserved. HUD text accounts for the selected font's width, number alignment and labels assembled from several text fragments.
- OpenTDM-X is now available in mod configuration profiles, with four file-based and four saved profiles. Existing BaseQ2, OpenTDM and OpenFFA profiles are preserved.
- The command overlay now includes OpenTDM-X with the OpenTDM commands and a bot section: opponent selection, difficulty, ping adaptation, style and gameplay presets. Server rules determine which actions are available.
- New settings have Russian and English descriptions in the console, Cvar Browser, hints and tooltips. Unknown server layouts retain the standard renderer; demo playback does not send server menu commands.
- The AVFX preset generator now uses updated values for several settings whose ranges were clarified in HF4.
- Added lossless and high-quality JPEG XL, 10-bit and 12-bit AVIF PQ, and Ultra HDR JPEG for HDR screenshots. Choose a format under “HDR Settings → HDR Screenshots”. JXR is the default.
- The `screenshothdr all` command saves the same HDR frame in all six formats and reports each file’s size and write time.
- The modern OpenTDM-X, OpenTDM, and OpenFFA HUD has separate backgrounds for the followed player’s name in live play and in demos. The background defaults to on in live play and off in demos.
- Local item timers freeze when DM2 or MVD2 playback is paused and resume when playback continues.

Search and navigation

- Search is available in the main menu, the in-game menu and their submenus. Enter a Russian or English label or a console variable name. Search also recognizes text typed with the wrong keyboard layout. Selecting a result opens its page and highlights the setting.
- Search follows the current availability of settings and includes personal sections and the OpenTDM-X catalog. The search field uses the current theme colors. Its animated border can be switched off independently.
- Menu settings can place a tab strip on the left, right, top or bottom. The flat menu remains the default. The strip appears in submenus, with a line in the theme color connecting the selected tab to its page.
- The strip can be fixed in place and centered. Side tabs use the available screen height, and long strips scroll. A button opens the side strip when space is tight.
- Press Ctrl and the arrow toward the strip to focus it. Use the arrows along the strip to select a tab, Enter to open it, and Ctrl and the opposite arrow to return to the page. Page transitions include page turn, fold, fade and dissolve. You can also switch transitions off.
- With no map loaded, Esc and the right mouse button keep the main menu on screen. In a submenu they take you back one page. At the root of the in-game menu they return you to the game.

Favorites

- Drag a tab with the left mouse button into an empty part of the screen to add it to your favorites. Click a favorite to open its page. Favorites are available whenever the menu is open, including when the tab strip is hidden.
- Drag a favorite again to move it. To remove it, right-click it and choose Delete. The list and its positions are saved separately in the player profile. Favorites are enabled by default.
- While dragging, alignment guides show matching edges, centers and equal spacing. A light trail shows which page a click opened or which row a search found. Each effect can be switched off independently.

Adjust settings from the game view

- The in-game menu now includes “Pick a setting on screen.” Click the crosshair, weapon in hand or HUD area to open its settings. You can also point at the visible shape of a model. Players, monsters, corpses, weapons and items open their group settings. Props open model lighting, and map mechanisms open surface settings.
- In crosshair settings, hold “Compare before / after” to see the original and current crosshairs side by side. Move the mouse to slide the divider. The comparison uses the game view on a map and a preview when no map is loaded.

Competitive play

- Multiplayer mod settings now offer separate profiles for baseq2, OpenFFA, OpenTDM and OpenTDM-X. Choose Maximum responsiveness, Balanced or Off. The profile stays active across map changes on the same server and clears on disconnect. The player's saved graphics settings are preserved.
- Both presets disable AVFX, bloom, BSP tessellation, screen filters and underwater distortion, limit supersampling and skip forced gl_finish waits. Balanced keeps the player's dynamic lighting and highlight settings. Both presets respect the player's choices for rocket trails, particles and impact effects.
- Maximum responsiveness also disables dynamic lighting, highlights, item animation, surface styling, sharpening and color grading. The client requests presentation without waiting for vertical sync. Classic brightness and modulation controls remain available.

Latency meter and HUD

- Each mod has an optional meter with values and history graphs. Render measures from the start of rendering until the frame presentation call returns. Input measures from the client handling gameplay input to the same point. GPU shows elapsed graphics processor time when hardware timestamps are available. Input shows a dash during intervals with no input.
- The meter stays visible over the menu. Drag it to a new position, adjust its opacity and font, or choose line and background colors and theme inheritance. The refresh interval ranges from 0.1 to 5 seconds and defaults to 1 second. The meter is off by default.
- Automatic item timer placement in OpenFFA, OpenTDM and OpenTDM-X accounts for the width and scale of the mod HUD. Timers sit to the left of the numbers and long rows wrap on narrow screens. Manual coordinates remain available.
- The glowing border now follows the selected menu tab when the ribbon moves. Switching tabs with the high-contrast color theme no longer leaves a bright rectangle at the previous position.

Animated menu themes

- Menu settings now offer 26 full-screen themes. Snow, rain and blizzards move behind the controls. Branching lightning lights up the menu during a storm, waves move across the sea, trees sway and sunlight shifts across the forest floor. The night sky features stars, meteors, a comet and a moving Moon.
- Scenes include Erotica, Romance, Love, Gangsters, War, Cyberpunk and Volcano. The Quake II themes animate a foundry with the game's emblem and a Strogg reactor. Wide displays can use panoramas 5376 pixels across.
- Choose a ringed planet, a lunar or Earth flyby, the Sun, a black hole, an ice world or a tidal world. The flybys approach the surface and pull back to show the entire disc. Lunar maps up to 8K and Earth maps up to 16K are selected according to GPU capabilities.
- Separate sliders control the background and moving effects. Higher values make the layer more visible. Theme audio has its own switch and volume control. Closing the menu stops scene updates, drawing and theme audio.

FAQ and shortcuts

- The CVAR browser has a bilingual FAQ with 135 questions in 14 categories. The All tab also searches questions. Follow a link in an answer to a variable or settings page and return to the question. Long answers support scrolling and text copying.
- Added 31 pairs of Russian and English shortcuts. Use /esports for competitive settings, /menuthemes for animated scenes and /faq for help. Shortcuts also open player smoothing, mod HUDs, lighting presets, fonts and other settings.

Menu drop-down lists

- Double-click a choice field to open its list beside the row. A single click still cycles to the next value. Press Space to open the focused list from the keyboard.
- Scroll with the mouse wheel or scroll bar, or navigate with the arrow keys, Page Up, Page Down, Home and End. Click a value or press Enter to select it. Esc, right-click or a click outside dismisses the list and keeps the previous value. Browsing the theme list loads a new scene only after confirmation.
- The full and multiplayer menus support drop-downs, including long map lists and the separate colour editors for player models, item timers and demo analytics.

Animated themes

- Added 35 full-screen menu themes, bringing the total to 61. The new scenes support separate background and effect opacity, a sound switch and volume control.
- Four new Quake II scenes feature glowing slag, a gateway with orbiting particles, a snowbound outpost and a bioreactor filled with luminous spores.
- New nature scenes feature moving polar lights, a sand front, a tornado, volcanic sparks, breaking surf, reef fish, drifting ice crystals, a waterfall, meteors, falling leaves, canyon fog and reflections in a luminous cave. Cats run through an alley, geese fly in formation, fireflies pulse and butterflies cross a meadow.
- Added 15 holiday themes. In Frostwood, the Snow Maiden smiles and beckons, Father Frost winks and shakes his staff, and a fox and hare run between decorated trees. Revellers raise their glasses in City toast, coloured lights chase across the tree as fireworks rise in Festive fir, and snow falls over the Strogg holiday arena.
- The other holiday scenes are Polar express, Toy workshop, Ice rink, Roof sleigh, Snow globe, Yule harbor, Gingerbread, Midnight bells, Lantern parade, Ice palace and Frost mail.
- Two new sound loops accompany the holiday scenery. A celesta melody plays in Frostwood, Toy workshop and Snow globe. Bells accompany Festive fir and Midnight bells.

Network lifts

- Fixed camera stutter when riding lifts on high-tick-rate servers with uneven snapshot arrival times.

Console export

- Fixed garbled text in files saved with condump. Highlighted English text, including OpenTDM match settings, now exports correctly, even when the same line also contains Cyrillic text and punctuation.


HUD

- The client remembers the ping graph mode, position and range, along with the network warning level. In Size & Layout, turn the graph off or select a transparent or gray background. Performance HUD placement and appearance also persist across restarts.

Documentation

- Updated the bilingual reference and guides. The command reference preserves vertical bars inside a single setting name. The audio guides now group related defaults in continuous tables.

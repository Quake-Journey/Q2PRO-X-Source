Q2PRO-X 1.6 HF8 by ly
Changes since 1.6 HF7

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

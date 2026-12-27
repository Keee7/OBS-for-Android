# Interface Overview & Touch Controls

OBS for Android automatically switches between two UI layouts based on available logical dimensions: when logical width is `< 952` or height is `< 552`, it switches to **Phone Compact Mode**; with ample screen space, it expands into the **Tablet Full Workspace**. *(Note: annotated callout screenshots show Chinese UI labels with matching numbered regions below.)*

## 1. Tablet Full Workspace

![Tablet Full Workspace Overview](../../images/fig01-tablet-workspace.webp)

1. **Scenes**: Switch between prearranged layouts (such as "Gameplay", "BRB", or "Facecam Only").
2. **Sources**: Manage layers inside the current scene, stacked **top-to-bottom** (higher items draw over lower items). Toggle the eye icon to show/hide or the lock icon to prevent accidental drags.
3. **Canvas Preview & Zoom**: View the live composite in real time with **two-finger pinch-to-zoom and pan** directly on the canvas, or use `- / +` at the bottom (keeping **Scale to Window** is recommended for daily use).
4. **Context Toolbar**: Select a source to reveal quick buttons for **Properties** and **Filters**; interactive sources (like Android Browser) also display **Interact**.
5. **Audio Mixer**: Live level meters, mute toggles, and Advanced Audio Properties.
6. **Scene Transitions**: Choose transition style and duration between scenes (defaults to **Fade 300 ms**).
7. **Controls & `☰` Menu**: Houses the `☰` main menu, **Settings**, **Start Streaming**, **Start Recording**, and **Studio Mode**.
8. **Status Bar**: Shows active stream/recording timers, CPU usage, and current FPS.

## 2. Phone Compact Mode

![Phone Landscape Compact Mode](../../images/fig02-phone-workspace.webp)

On smaller screens, the layout adapts for one-handed or quick touch control:
* **Sources above Scenes**: Frequently toggled layer controls sit at the top-left.
* **Tabbed Audio Mixer & Transitions**: Merged into a tab switcher at the bottom so the center preview keeps maximum space.
* **Auto-Hiding Context Toolbar**: Collapses when no source is selected and appears cleanly once you tap a source.
* **Two-Column Controls**: Prevents vertical crowding and stays usable inside split-screen or Freeform windows.

## 3. The `☰` Hamburger Menu

All top-level desktop menus live inside the `☰` button in Controls:

![Hamburger Menu and Tools Submenu](../../images/fig03-hamburger-and-tools.webp)

* **File (F)**: Open recordings folder, **Remux Recordings**, exit app, etc.
* **Docks (D)**: Show or hide panels (**Scenes**, **Sources**, **Audio Mixer**, **Scene Transitions**, **Controls**, **Stats** with standalone **Floating Stats** window, etc.), toggle **Lock Docks (L)**, or tap **Reset Docks (R)** to restore the default layout.
* **Profile (P) / Scene Collection (S)**: Create, switch, or export/import backups through the Android system file picker.
* **Tools (T)**: Open **Auto-Configuration Wizard**, **WebSocket Server Settings**, **Scripts (Lua)**, **Automatic Scene Switcher**, [**Plugin Manager**](../advanced/plugins.md), and **NDI® Settings…**.
* **Help (H)**: View or export **Log Files**, **Restart in Safe Mode**, **Check for Updates**, and view **About** info.

## 4. Projectors, Quick Controls & Mobile Capabilities

* **External HDMI/DP Fullscreen Projector & Windowed Projectors**: Long-press the preview canvas or any source to open the context menu—select **Fullscreen Projector** to output a clean feed directly to an external HDMI/DP monitor via Android `Presentation` (with saved display identity), or open a **Windowed Projector** you can drag freely on screen.
* **Notification, Floating & System Quick Controls**: Enable **Notification quick actions**, **Enable floating quick controls**, and one-tap Android **Quick Settings tiles** (Record, Stream, Save Replay, Floating Controls) under **Settings → General**; long-press the OBS Studio app icon on your home screen for **Record**, **Stream**, and **Safe Mode** shortcuts (see [Background Keep-Alive Guide](../streaming-and-recording/background-keepalive.md)).
* **Edge-to-Edge Safe Insets & Mobile Navigation**: Automatically pads around display cutouts, rounded corners, and system gesture zones; supports closing non-modal dialogs with the **Android Back key** and automatically groups third-party plugin docks as tabs in the right panel on phones.
* **Touch-Scrollable Lists & Faster Settings**: Playlists, script lists, and other editable lists natively support single-finger touch scrolling, selection-preserving drag-and-drop, and long-press menus; the Settings dialog uses lazy page loading and instance reuse for faster opens.

## 5. Usage Tips

* **Merge Panels into Tabs (Save Phone Space)**: On phones (and tablets), you can group multiple docks into a single tabbed area. Uncheck **Lock Docks (L)** under `☰` → **Docks (D)**, then drag any dock's **title bar** onto the **center area** of another dock until it highlights and release to merge them into bottom tabs (your layout is saved automatically; tap **Reset Docks (R)** anytime to restore the default layout).
* **Hide Unused Panels via Docks Menu**: To free up canvas space on a small phone screen, open `☰` → **Docks (D)** and uncheck any panels you don't currently need (such as **Stats**, **Scene Transitions**, or **Scenes**) to hide them; check them again whenever needed.
* **Drag & Lock**: Tap and drag an item directly in the preview canvas to move or resize via corner handles; enable the lock icon beside finalized layers to prevent accidental touches while live.
* **Keep Screen Awake**: Go to **Settings → General → Output** and check **Keep screen awake during streaming or recording** when monitoring OBS on screen.

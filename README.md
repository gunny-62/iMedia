# iMedia

**iMedia** is a native in-game smartphone music player, custom vehicle & earbuds radio, live word-synced lyrics viewer, equalizer, wallpaper manager, and **iHack** world audio & overload tool. It runs as a pure `ViceHook` ASI plugin (`mods\iMedia.asi`).

<p align="center">
  <img src="docs/screenshots/now_playing_widget.png" width="460" alt="Now Playing Homescreen Widget" />
</p>

<p align="center">
  <img src="docs/screenshots/soundcloud_playing.png" width="215" alt="Now Playing" />&nbsp;&nbsp;
  <img src="docs/screenshots/live_lyrics.png" width="215" alt="Live Word-Synced Lyrics" />&nbsp;&nbsp;
  <img src="docs/screenshots/artist_explorer.png" width="215" alt="Artist Explorer" />
</p>

<details>
<summary><b>More Screenshots — Audio Sources & Player Themes (Apple Music, Spotify, SoundCloud)</b></summary>
<br />
<p align="center">
  <img src="docs/screenshots/now_playing.png" width="165" alt="Apple Music Now Playing" />&nbsp;
  <img src="docs/screenshots/audio_sources.png" width="165" alt="Audio Sources" />&nbsp;
  <img src="docs/screenshots/apple_music.png" width="165" alt="Apple Music" />&nbsp;
  <img src="docs/screenshots/spotify.png" width="165" alt="Spotify" />&nbsp;
  <img src="docs/screenshots/soundcloud.png" width="165" alt="SoundCloud" />
</p>
</details>

---

## Features

### iMedia Player & Custom Radio
- **Multiple Music Sources:** Play from **Spotify**, **Apple Music**, **SoundCloud**, **YouTube / Live URLs**, or **Local Music** (`mods\iMedia\music\`).
- **Modern Phone UI:** Dynamic album-art gradient background, **Now Playing** homescreen widget, **Artist Explorer** (popular songs & albums), **Playlists**, **Up Next Queue**, and **`...` More** menu (Listening History & Clipboard URL playback).
- **Seamless In-World Playback:** Listen through vehicle stereos, **Earbuds** on foot, nearby parked vehicles, or take over store, nightclub, and other public PA speakers across the world with **iHack**, with quick radio overlay controls while holding **`D-Pad Left`** (**`LT` / `RT`** for volume, **`X` / `B`** for previous/next track).

### Live Word-Synced Lyrics
- **Real-Time Sync:** Full-screen word-by-word and line-synced lyrics with smooth line transitions and active-word fill animations (plus clean static lyrics fallback when unsynced).
- **Seek to Lyric:** Scroll with **`D-Pad Up / Down`** or the **Mouse Wheel** and press **`A`** on any line to jump straight to that moment in the track.

### Equalizer, Spatial Acoustics & Haptics
- **In-Phone Audio Settings:** Choose from **8 10-Band EQ presets** (*Flat, Bass Boost, Hip-Hop, Club / EDM, Rock, Vocal, Treble Boost, Late Night*) and **7 Spatial Reverb modes** (*Auto, Off, Car Cabin, Small Room, Store / Diner, Nightclub, Arena*).
- **Clean Pause & Controller Haptics:** Automatically silences playback on the Pause Menu and Map, and drives music-reactive bass haptics alongside full DualSense and Xbox/XInput controller vibrations.

### Wallpaper Manager
- **Upload Your Own Custom Images:** Add or upload your own `.png`, `.jpg`, or `.webp` images (`mods\iMedia\wallpapers\`) to customize your phone homescreen wallpaper.
- **Continuous-Scroll Gallery:** Browse **Custom Wallpapers**, **Shared Gallery** photos, and **Stock Wallpapers** in one scrollable page under **Settings → Wallpaper**, and apply new wallpapers instantly with no restart required.

### iHack World Audio & Overloads
- **3D Speaker Hijacking:** Route your active `iMedia` stream directly into world speakers, club sound systems, boomboxes, and vehicle stereos.
- **Remote Overloads & Virus Mode:** Trigger timed explosive overloads on speakers, vehicles, ATMs, cash registers / POS card readers, and pedestrian phones (with native 3D incoming ringtones, natural stand-up/answer reactions, and live position-matched dismemberment), with a configurable **Detonation Timer (`5s`–`10s`)**, **Cellphone Blast (`Heavy` / `Compact`)**, and optional **iHack Virus Mode** proximity spread inside Phone **Settings**.

### Ringtone & Text Alert Manager
- **Native & Custom Ringtones / Text Tones:** Choose from all **11 built-in native ringtone options** (*Silent, Wind Chimes, Dreamy, Beeps, Retro, Beam Me Up, Bugging, Echo, Samba Nights, Digital Raindrops, Eerie*) and **4 native text alerts** (*Text Arrive, Notification, Message Sent, Ring Single*), or drop custom `.mp3`, `.wav`, `.ogg`, `.flac`, `.m4a`, `.aac`, or `.wma` files into `iMedia\ringtones\` (`mods\iMedia\ringtones\` or `plugins\iMedia\ringtones\` under VISE) — all selectable from **Settings → Ringtone** with live highlight auto-preview.

### VISE Compatibility
- **Automatic VISE Integration:** When **VISE** (`vise_core.dll`) is detected, iMedia automatically registers **iMedia** and **iHack** through VISE's native phone app API (`phone_app_add` / `picture_rgba`) instead of expanding the 16-slot homescreen array — preserving VISE's multi-page phone navigation (Page 1 ↔ Page 2) with full icons, no `imedia_diag_no_phone_ui.txt` workaround required.

### SafeZone Combat Freedom
- **Unrestricted Interior & SafeZone Combat:** Draw, aim, ADS, fire, and use weapons or explosives freely inside interiors and safezones without forced holstering or combat locks.

---

## Installation

1. Download the latest release `.zip` from **Releases** and extract it anywhere.
2. Close the game if it is running.
3. Run **`Install-iMedia.bat`** for automatic setup (it automatically cleans up any legacy `iMedia.dll` or duplicate `ViceHook.dll` conflicts and preserves existing loaders).
4. Or install manually: copy `mods\iMedia.asi` and the `mods\iMedia\` folder into your launcher's `mods\` folder (only copy `mods\ViceHook.dll` if you do not already have one, and delete any old `iMedia.dll` from previous builds). Launchers without a built-in `mods\` loader can also copy `optional-loader\xinput1_4.dll` next to the launcher executable.
5. Launch the game normally.

> **Uninstall:** Close the game and run **`Uninstall-iMedia.bat`** to remove `iMedia` cleanly (with an optional prompt to delete or keep your saved music, playlists, wallpapers, and settings in `mods\iMedia\`).

> **Custom Media:** Drop `.mp3` / `.flac` / `.ogg` / `.wav` tracks into `iMedia\music\`, `.png` / `.jpg` / `.webp` wallpapers into `iMedia\wallpapers\`, and custom ringtones / text alerts into `iMedia\ringtones\`.

> **VISE Users:** Place `iMedia.asi` and the `iMedia\` folder in VISE's `plugins\` folder. iMedia automatically detects VISE and routes both phone apps through VISE's native multi-page phone grid (remove any old `imedia_diag_no_phone_ui.txt` file if you previously used it as a workaround).

---

## Controls

- **Open iMedia / iHack:** Launch **iMedia** or **iHack** from the phone homescreen, or tap the **Now Playing** widget.
- **Quick-Launch iHack:** Double-tap **`D-Pad Right`** or press **`RB + D-Pad Right`** on foot (with the phone closed).
- **Hack or Overload Targets:** Aim at a target in `iHack` and hold **`RB` / `R1`** (or **`Q`**) to hijack audio, or hold the overload prompt to arm/detonate.
- **Quick Radio Controls:** Hold **`D-Pad Left`** to adjust custom radio volume (**`LT` / `RT`**) or skip tracks (**`X` / `B`**).
- **Phone Settings:** Open the native **Settings** app for **Equalizer**, **Wallpaper**, **Now Playing Widget**, **Theme Color**, **Detonation Timer**, **Cellphone Blast (`Heavy` / `Compact`)**, and **iHack Virus Mode**.

---

*Independent community plugin licensed under the [GNU General Public License v3.0](LICENSE). Not affiliated with or endorsed by any game publisher, platform holder, or music streaming service. All trademarks belong to their respective owners.*

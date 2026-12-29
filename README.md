# BlastIRC

[![License: MIT](https://img.shields.io/badge/license-MIT-blue)](LICENSE)
[![Wayland](https://img.shields.io/badge/display-Wayland-orange)](https://wayland.freedesktop.org/)
[![Flatpak: download](https://img.shields.io/badge/Flatpak-download-4A90D9)](#flatpak)
[![Nix](https://img.shields.io/badge/package-Nix-5277C3)](#nix)

A native IRCv3 client for Wayland on x86-64 Linux. Connect directly or through soju or ZNC.

![BlastIRC showing a channel, grouped messages, and unread counts](assets/screenshot.png)

## Install

### Flatpak

Download the [x86-64 Flatpak](https://github.com/trevarj/BlastIRC/releases/download/v0.1.0/BlastIRC-v0.1.0-x86_64.flatpak) ([SHA-256](https://github.com/trevarj/BlastIRC/releases/download/v0.1.0/BlastIRC-v0.1.0-x86_64.flatpak.sha256)). Flathub supplies the Freedesktop 26.08 runtime, not the app.

```sh
flatpak remote-add --user --if-not-exists flathub https://flathub.org/repo/flathub.flatpakrepo
flatpak install --user --bundle ./BlastIRC-v0.1.0-x86_64.flatpak
flatpak run io.github.trevarj.blastirc
```

File picking and link opening require an XDG Desktop Portal backend. Direct transfers can save to Downloads. Unlike the Nix build, the Flatpak doesn't bundle an English dictionary or word-frequency data.

<details>
<summary>Build the Flatpak from source</summary>

Build from a checkout with `flatpak`, `flatpak-builder`, and `appstream`. On Nix, `nix develop .#flatpak` provides all three.

```sh
flatpak remote-add --user --if-not-exists flathub https://flathub.org/repo/flathub.flatpakrepo
flatpak-builder --user --arch=x86_64 --install-deps-from=flathub --install \
  --disable-rofiles-fuse --force-clean --repo=build-flatpak-repo \
  build-flatpak io.github.trevarj.blastirc.json
flatpak run io.github.trevarj.blastirc
```

To create a shareable bundle:

```sh
flatpak build-bundle --arch=x86_64 \
  --runtime-repo=https://flathub.org/repo/flathub.flatpakrepo \
  build-flatpak-repo build-flatpak/BlastIRC.flatpak io.github.trevarj.blastirc
```

</details>

### Nix

From the checkout:

```sh
nix run .
```

Use `nix build` to get `./result/bin/blastirc`. Run `nix run .#install-dev` to build the checkout and install the **BlastIRC (Dev)** desktop launcher and `blastirc` in `$XDG_BIN_HOME` (default `~/.local/bin`). If Noctalia 5.8 or later is installed, it also enables the local Blast Activity widget on an existing bar, immediately if Noctalia is running or on its next start. If Noctalia is absent, only the app is installed. The installer leaves Noctalia’s declarative config untouched and stores the placement in its writable settings. The launcher rebuilds from the checkout when opened, and the widget loads its scripts directly from that checkout. The dev app shares the main profile, so quit any regular instance first. Rerun the installer after changing the flake or lockfile.

## Connect

- Choose a server and nick, then **Save and connect**. TLS is on by default. Plaintext exposes messages and passwords.
- For soju, use **Settings → Networks → Add soju account** and enter your account name without a `/network` suffix. For a self-signed certificate, verify its SHA-256 fingerprint with the administrator before trusting it.
- Open `irc://` and `ircs://` links from your desktop or pass one to `blastirc`. Use `blastirc --profile-dir ~/IRC-work` for separate settings and history. BlastIRC uses the system keyring for credentials.

## Features

- IRCv3 replies, reactions, typing, read markers, and server history where supported.
- Summarize up to 2,000 recent retained messages in a channel or DM with a local [ACP](https://agentclientprotocol.com/) agent. Click the robot in the chat header for a general summary, or right-click it to pick a one-time topic or a lower message count. Completed summaries are saved in the **Chat Summaries** buffer, available from the buffer picker or the robot’s menu. Closing the progress dialog leaves the summary running. **Copy Markdown** preserves the original. BlastIRC uses saved local history without requesting older messages from the IRC server. Summarizing shares the selected messages with the configured agent and its provider; use an agent you trust with its tools disabled.
- In **Settings → Chat → Chat summaries**, use `omp --mode acp --no-tools --no-session`, [`codex-acp`](https://github.com/agentclientprotocol/codex-acp), or [`claude-agent-acp`](https://github.com/agentclientprotocol/claude-agent-acp) after installing the corresponding executable. **Test agent** checks the command and queries its models without sending a prompt. Pick an advertised model, enter an exact ACP model ID, or leave it blank for the agent’s default. Set **Agent work directory** to an absolute path to run the agent there, or leave it blank for a private temporary directory. The executable must be available to BlastIRC; the Flatpak does not run host executables.
- Search across networks, bookmark messages, and jump to a message from a desktop notification. Closing the window keeps you connected while a system tray or Blast Activity widget is available.
- Emacs-style editing, configurable keys, and command, nick, and emoji completion. Press `Alt+X` to find buffers, settings, or commands. Use `messages:` to search history, or `Ctrl+X B` to switch chats.
- Choose **Insert text…** from the composer menu or `Alt+X` to search Unicode by name or code point. Search `lenny` for variants or `ascii` for one-line art. The empty search shows your recently inserted characters and faces. Type `:shrug:`, `:lenny:`, or `:tableflip:` for inline face completion.
- Bubble or traditional IRC layouts, separate interface and message fonts, and optional transparency and blur.
- Per-chat notification rules, highlight words, and cross-network chat categories.
- Open **Aquarium Creator** with `/aquarium` or `Alt+X`. `/glassfall` opens the same tank for that channel. Use **Materials** to pour and drain water, paint all ten Glassfall materials, or burn and blast the chat scenery with Fire and TNT. **Decor** adds plants, coral, rocks, and driftwood. Rocks sink; driftwood sinks more slowly in water. **Animals** lets you place and feed fish, crabs, and turtles; predators eat smaller fish and grow.
- In **Flow**, place a **Pump** intake and outlet to recirculate existing water. The pump controls pause (`P`), reverse (`V`), change speed (`=`), filter dye from the water it moves (`G`), or unlink the pump (`Delete` with Pump selected). Hold **Probe** in the tank to read depth and current; aim at an animal to see its species, hunger, and growth too. Click **Air stone** to place one or toggle it; right-click it to remove it. Brush **Dye** into water to see where it flows; right-drag removes only dye. Swimming animals can leave brief wakes.
- **Freeze** stops the whole tank without disabling its tools. **Step** advances it by one 30 Hz tick, and **Resume** continues without catching up on paused time. You can also use `Z` and `.` (gamepad Start and Back). The freeze state stays with the channel’s tank, even when you reset its contents.
- Use **Move** (or `M`) to drag animals, decorations, food, or loose material. Use `[` and `]` to cycle tools in the current category, or `1`–`9` and `0` for the ten materials. You can aim with arrow keys and use the selected tool with `Space`, or aim with the gamepad stick and use `A`. Right-drag with material tools erases loose material. **Reset** restores the scenery and clears the tank. Press `Esc`, choose **Back to chat**, or click the composer to return.
- In **Fuse Climb**, jump on letters, avatars, names, timestamps, and loaded preview cards. You can press jump just before landing or just after stepping off a ledge. Hold and release `B` to build a scaffold. Aim at one and hold and release `X` (gamepad `LB`, right stick to aim) to reclaim its scrap; step off it first. Hold the right mouse button to use the jetpack. The jetpack and blaster share fuel; armored avatars take three hits and drop a power-up.
- On clearing **Fuse Climb**, see your time, personal best for that course, and medals for using no jetpack or no scaffolds. The clock starts on your first gameplay action. A live message that changes the course makes the current time ineligible for comparison; use `R` or **Reset** to try the updated course. Records stay in memory. Press `Esc` or **Back to chat** to leave. The games use the current chat layout and never change the conversation, send messages, or mark the channel read.
- Open **Blast Breakout** with `/breakout` or `Alt+X`. Bounce balls off letters, names, avatars, timestamps, reactions, and loaded preview cards. Move the paddle with the mouse, arrow keys, or the gamepad’s left stick. Drag and release to aim and serve, or aim with `Q`/`E` or the right stick and serve with `Space` or gamepad `A`. Choose **Spark**, **Core**, or **Ember** with `1`–`3` or the gamepad bumpers. Balls collect power-ups themselves. Serve again whenever a ball is lost; `R` resets the board and `Esc` returns to the intact conversation.
- In **Blast Breakout**, a ball that collects **Grow** becomes larger and hits harder. Use **Asteroids**, `M`, or gamepad `Y` to add rocks where there is room. Spark bounces off them, Core blasts them on impact, and Ember or an ignition-powered Spark lights a short fuse. The blast damages nearby targets on the game board only.
- Game controls follow interface zoom, while balls, players, and tools follow message zoom. Changing the zoom, chat layout, or playable pane size rebuilds the board. Moving between displays keeps the current game when the layout still fits; if the new density reflows the chat, the board rebuilds to keep collisions aligned with the text.
- Review files before uploading, with metadata removal for supported images. Direct transfers support DCC and Secure DCC; both expose your IP and do not authenticate the peer.

## Blast Activity for Noctalia

If you use `nix run .#install-dev`, no separate plugin source or bar setup is needed. For a packaged BlastIRC, add `https://github.com/trevarj/BlastIRC` as a Noctalia plugin source, enable **Blast Activity**, and add `trev/blast-activity:strip` to the end of a bar. The plugin uses `blastirc` on Noctalia’s `PATH` unless an absolute executable is set in its advanced settings. It uses the normal XDG profile and does not read the chat database.

Blast Activity stays visible while BlastIRC is running, even in the background; when it is hidden because BlastIRC has quit, start BlastIRC with your usual launcher. Hover to see active chats. Click an avatar to open that conversation, or click the badge to bring BlastIRC forward. Right-click the badge or click **+N** for the chat list, next mention and Quit. Click the double-check icon in the expanded strip or choose **Mark all as read** in the actions panel to confirm marking chats read on all networks in the current profile, including DMs, muted and archived chats, without focusing BlastIRC. For keyboard access, bind `noctalia msg panel-toggle trev/blast-activity:panel`. Hovering does not mark messages read. Whether the compositor grants focus when opening BlastIRC depends on its activation policy; the bar does not supply a Wayland activation token.

Under **Settings → Data & Storage → Desktop integration**, you can hide the separate system tray icon. Channel previews are off by default. When enabled, the widget can show up to three recent unread channel messages while logind reports the session active and unlocked. Click a preview message to jump directly to it in BlastIRC. Direct messages share chat metadata and counts, never message text. If the last widget or tray host disappears while BlastIRC is hidden, the window reopens.

## Screenshots

**Direct messages:** Grouped bubbles, replies, and reactions.

![Grouped direct-message bubbles with an inline reply and reaction](assets/screenshot-dm.png)

**Chats picker:** Switch between channels and direct messages from the keyboard.

![Chats picker listing channels and direct messages](assets/screenshot-chats.png)

[MIT license](LICENSE) · [Development and design](UI-DESIGN.md)

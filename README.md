<div align="center"><img src="assets/icon.png" alt="BlastIRC" width="192"></div>

<div align="center"><img src="assets/screenshot.png" alt="BlastIRC channel with grouped two-line messages, a mention, and unread counts" width="768"></div>

# BLAST IRC

A native IRCv3 client for x86_64 Linux and Wayland; X11 and Xwayland are not supported.

## Getting started

On x86_64 Linux with a Wayland session, build and install the Flatpak from a checkout. You need `flatpak`, `flatpak-builder`, and `appstream` (or use `nix develop .#flatpak` for the pinned tools). The first build downloads the Freedesktop 26.08 SDK and runtime from Flathub.

```sh
flatpak remote-add --user --if-not-exists flathub https://flathub.org/repo/flathub.flatpakrepo
flatpak-builder --user --arch=x86_64 --install-deps-from=flathub --install \
  --disable-rofiles-fuse --force-clean --repo=build-flatpak-repo \
  build-flatpak io.github.trevarj.blastirc.json
flatpak run io.github.trevarj.blastirc
```

For file picking and opening web links, your Wayland session needs an XDG Desktop Portal backend. Direct transfers can save into the desktop’s Downloads directory. The Flatpak uses runtime and system fonts and does not include the Nix package’s English dictionary or word-frequency file.

To share the build as a bundle:

```sh
flatpak build-bundle --arch=x86_64 \
  --runtime-repo=https://flathub.org/repo/flathub.flatpakrepo \
  build-flatpak-repo build-flatpak/BlastIRC.flatpak io.github.trevarj.blastirc
```

From a checkout with Nix:

```sh
nix run .
```

To build separately, use `nix build .#default` and run `./result/bin/blastirc`; for development setup, see [Development and design](UI-DESIGN.md#verification-contract).

Run `nix run .#install-dev` from the checkout root to build the current source and install **BlastIRC (Dev)** in your app launcher. If the build fails, the launcher is left untouched. Opening it later rebuilds only what changed, including uncommitted edits, using the development environment cached at installation. Rerun the installer after changing the flake or its lockfile. It shares your BlastIRC settings and history; quit the stable instance first. No NixOS rebuild is needed.

On the welcome screen, choose a server and nickname, add any auto-join channels, and select **Save and connect**. TLS is on by default. For a plaintext listener, turn off **TLS** under **Advanced options** and use the listener's port. Plaintext exposes messages and passwords to the network.

For soju, choose **Add soju account** in **Settings → Networks**, enter the bouncer endpoint and base-account identity without a `/network` suffix, then set **Password (SASL PLAIN)** credentials and select **Save and connect**.

If a TLS server or soju bouncer uses a self-signed certificate, choose **Review certificate…** after the connection fails. Confirm the SHA-256 fingerprint with the server administrator before selecting **Trust**. Trust applies only to that hostname, port, and certificate; manage it in the network's settings.

Open `irc://` and `ircs://` links from your desktop or pass one to `blastirc`, for example `blastirc 'ircs://irc.libera.chat/#libera'`. BlastIRC asks before using an unfamiliar address or opening a plaintext link.

Use `blastirc --profile-dir ~/IRC-work` for a separate, movable profile. Its `config`, `data`, and `cache` directories keep settings, trust, and history separate from the default profile. Quit before moving the directory; system keyring secrets stay with the system keyring, not the profile.

## Features

- Connect directly or through ZNC and soju with TLS, SASL authentication and native soju network management. Configure HTTP CONNECT or SOCKS5 per network; remote previews, uploads, avatars and direct transfers are unavailable through a proxy. Store IRC and upload credentials in the system keyring.
- Choose messenger bubbles, adaptive traditional IRC rows or Traditional · two-line with indented message text. Bubbles and two-line group consecutive messages by sender and displayed minute.
- Adjust message spacing, the chat clock and day dividers under **Appearance → Messages**. Use **Quote as text** for clients without reply tags, or `/format` and `/plain` to choose between typed formatting and literal text.
- Use keyboard navigation, command and nickname completion, emoji completion and Emacs-style editing. Open **Chats** with `Ctrl+X B`, or cycle through unread channels and DMs with `Ctrl+X Ctrl+Space`.
- Assign shortcuts in **Settings → Keyboard**. New actions start unbound. IRC command shortcuts fill the composer without sending; Undo restores the previous draft.
- Exchange native IRCv3 typing indicators, replies, reactions and read markers, and load history when supported by the server or bouncer.
- Search retained history across networks by sender or conversation, bookmark messages, and filter mentions and reactions in Activity. Click a result or desktop alert to jump to the original message. Add private notes in a nick’s profile.
- Notifications default to DMs and highlights. Set a network or conversation to All, Highlights, Silent or Muted, and add highlight words, exceptions or replies to your messages. Muted chats retain their read position and show only highlight badges.
- With a compatible system tray, closing the window keeps BlastIRC connected. Click its icon to restore the window; colored IRC lettering distinguishes unread messages and highlights. Hover for counts or open the tray menu to jump to the next mention or quit.
- Arrange chats with manual ordering and cross-network categories, or hide muted chats until they are highlighted. Use `/list` to find channels and **Channel Tools** to manage lists the server supports.
- Use Geist for the interface and choose Sans (Inter), Mono (JetBrains Mono), or any installed font for the conversation, including nicknames and the composer. Customize fonts, weights, sizes, and Noctalia colors independently. Appearance also offers transparency and optional background blur on supported Wayland compositors.
- Review the exact file before upload. Supported images are stripped of identifying metadata and can optionally be resized. Zipline and Chibisafe are supported. Use `/dcc` for direct file transfers or Secure DCC with compatible peers; it exposes your IP and does not authenticate the peer.
- Set **Idle auto-away** in Chat settings on compatible Wayland desktops, or opt in to **Release checks** in Data settings. Release checks never install anything.

## Screenshots

**Direct messages:** Grouped bubbles, replies, and reactions.

![Grouped direct-message bubbles with an inline reply and reaction](assets/screenshot-dm.png)

**Chats picker:** Switch between channels and direct messages from the keyboard.

![Chats picker listing channels and direct messages](assets/screenshot-chats.png)

[MIT license](LICENSE) · [Development and design](UI-DESIGN.md)

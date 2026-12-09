# P1: Daily desktop workflows

- [x] Per-network and conversation notification levels
  Choose All, Highlights, Silent (unreads stay), or Muted (only highlights badge). A conversation can override its network.
  Implementation: Apply inherited policy at message ingest, unread calculation, sound and toast delivery; migrate existing mute without losing read positions. Check all levels and that a highlight can still badge without ordinary unread.
  Reference: [Lurker notifications](https://docs.lurker.chat/guide/notifications)

- [x] Desktop alerts for direct messages
  Notify for a new DM even when the sender does not type your nickname.
  Implementation: Emit eligible live-DM events in Application::receive and reuse grouped desktop alerts and message activation. Check no self-echo, replay, muted, or focused-app toasts.
  Reference: [Halloy direct messages](https://halloy.chat/configuration/notifications#types)

- [x] Custom highlight rules
  Highlight words or phrases beyond your nick; set exceptions and restrict by network or conversation.
  Implementation: Extend Application message classification and persisted mentions; use one result for transcript, tray, activity and eligible toast. Check exceptions and similarly named channels across networks.
  Reference: [Halloy highlights](https://halloy.chat/configuration/highlights)

- [x] Highlight replies to your messages
  Get a highlight for a tagged reply to your message, even if it doesn’t contain your nick.
  Implementation: Resolve the reply ID in the source buffer through memory or Storage and classify by original ownership. Foreign, missing and self-replies must not trigger; playback never toasts.
  Reference: [Halloy highlight events](https://halloy.chat/configuration/notifications#types)

- [x] Global history search
  Find messages across networks by sender, network, or conversation.
  Implementation: Run a scoped SQLite query on the existing worker; reuse source-bound result rows and jump navigation. Same nick, target and message ID on two networks must jump to the right source; never expose concealed or redacted bodies.
  Reference: [Lurker search](https://github.com/amiantos/lurker#features)

- [x] Message bookmarks
  Save a message and jump back to it after restart.
  Implementation: Store source references in SQLite, reuse transcript actions and source jumps. Closed and renamed chats stay reachable; retention or redaction never exposes the old body.
  Reference: [Lurker interaction guide](https://docs.lurker.chat/guide/interface)

- [x] Plain-text quote into draft
  Quote a message even for people whose clients do not support reply tags.
  Implementation: Reuse transcript source/readability checks and the draft editor; insert prefixed quote lines above the existing answer and use the normal multiline send path. Verify wire text with reply tags unavailable.
  Reference: [Lurker quoting](https://docs.lurker.chat/guide/interface#reading-and-writing)

- [x] System keyring credentials
  Keep saved IRC, soju and upload passwords out of BlastIRC’s configuration files.
  Implementation: Store Secret Service references in Storage. Migrate only once secrets are verified stored; prompt on locked/missing entries and never silently downgrade. Restart connects without credentials in the current config.
  Reference: [Halloy keyring](https://halloy.chat/guides/keyring)

- [x] Private image uploads
  Strip identifying metadata and optionally reduce image size. Review the exact version that will be uploaded.
  Implementation: Transform the file or clipboard image into a private staged file before preview/approval. Preserve orientation and animation; verify GPS metadata is gone and the original is untouched. Never claim unsupported images were cleaned.
  Reference: [The Lounge uploads](https://github.com/thelounge/thelounge/blob/master/client/components/Settings/General.vue)

# P2: Desktop depth and IRC interoperability

- [x] Reaction activity and filters
  Add reactions to your messages and source/sender filters to the existing global Mentions view.
  Implementation: Extend the synthetic view and source jumps. Persist reaction event order and stable identity, dedupe replay and honor removals/redactions. A late reaction to an old post sorts by reaction time.
  Reference: [Lurker reaction activity](https://docs.lurker.chat/IRCV3#reactions-sit-under-the-message)

- [x] Hide muted conversations until highlighted
  Tuck muted channels and DMs out of the sidebar without archiving. Keep pinned/current chats and highlights visible.
  Implementation: Apply a per-network sidebar filter, not a model removal. Quick switcher still finds hidden chats; new highlights reveal them and reading re-hides them.
  Reference: [Lurker buffer controls](https://docs.lurker.chat/guide/interface#buffers)

- [x] Argument-aware command completion
  Suggest the right nicks, channels or subcommands after the command name.
  Implementation: Extend commands.hpp grammar and Composer completion; keep usage visible for free text. Confirm /join, /msg and /bouncer offer different candidates and unlisted valid input still submits.
  Reference: [Lurker command completion](https://docs.lurker.chat/guide/slash-commands#completion)

- [x] Typed IRC formatting
  Convert Markdown and IRC-style tokens on request; literal text remains the default.
  Implementation: Add /format and /plain through existing command handling; convert only message bodies before splitting. Verify escaping, code, nesting and unchanged text sent to services.
  Reference: [Lurker typed formatting guide](https://docs.lurker.chat/guide/formatting#typed-formatting)

- [x] Adjustable space between messages
  Change vertical message spacing without changing type size or layout style.
  Implementation: Feed a bounded Appearance setting into transcript row geometry and invalidate layout. Verify that clicks, scroll anchors and grouping remain correct.
  Reference: [Halloy line spacing](https://halloy.chat/configuration/buffer#line-spacing)

- [x] Custom chat clock and date formats
  Choose 12-hour or 24-hour time, seconds, and date-divider format.
  Implementation: Use validated formatting preferences in transcript clock and day labels. Preserve chronological grouping and measure wide labels; verify across midnight in every message style.
  Reference: [Halloy buffer settings](https://halloy.chat/configuration/buffer)

- [x] Manual network and conversation order
  Drag or use keyboard actions to keep networks and chats in your preferred order instead of activity order.
  Implementation: Add an opt-in stable-ID order to the rail/sidebar projection; keep pin/friend behavior. Verify persistence across activity, reconnect and restart.
  Reference: [The Lounge sidebar](https://github.com/thelounge/thelounge/blob/v4.4.3/client/components/NetworkList.vue)

- [x] Cross-network sidebar categories
  Group channels and DMs across networks in collapsible categories; deleting a group does not leave chats.
  Implementation: Persist membership by stable buffer ID and project custom groups in sidebar.cpp. Check collisions, rename and group deletion with drafts kept intact.
  Reference: [Lurker categories guide](https://docs.lurker.chat/guide/interface#buffers)

- [x] Searchable channel directory
  Filter IRC LIST results by channel, users or topic, and join directly.
  Implementation: Route 321/322/323 through existing LIST tracking to a network-bound worker model; render a bounded directory. Verify concurrent requests stay separate and large or refused lists do not block typing.
  Reference: [Halloy channel discovery](https://halloy.chat/configuration/actions#click-channel-discovery)

- [x] Open IRC and IRCS links in BlastIRC
  Open a server or channels from a browser or another app, both cold and while running.
  Implementation: Register desktop scheme handlers and forward parsed destinations to the active instance before opening storage. Reject credentials/control characters; confirm unfamiliar endpoints or plaintext; preserve STS and pins.
  Reference: [Halloy URL schemes](https://halloy.chat/guides/url-schemes)

- [x] Private nick notes
  Keep personal notes from a nick’s profile. They never go to IRC.
  Implementation: Add an editor to the WHOIS dialog; key notes by network and IRC-casefolded nick in Storage. Identical nicks on separate networks remain independent.
  Reference: [Lurker user notes](https://docs.lurker.chat/guide/interface#reading-and-writing)

- [x] DM peer presence
  Show online, away, offline or unknown even without a shared channel.
  Implementation: Add MONITOR/WATCH subscription lifecycle to query state, respect capacity and reset on disconnect. A DM-only peer updates correctly; unsupported servers show unknown.
  Reference: [Lurker peer presence](https://docs.lurker.chat/guide/interface#direct-messages-presence)

- [x] Preferred nick fallback and regain
  Try configured backup nicks when yours is taken and reclaim your preferred nick when free.
  Implementation: Extend the 432/433/436 path in NetworkClient and reuse MONITOR where available. Rate-limit fallback checks; manual /nick and disconnect cancel pending regain, and bouncer-owned nick policy stays authoritative.
  Reference: [Lurker nick regain](https://github.com/amiantos/lurker#features)

- [x] Idle auto-away
  Mark yourself away after desktop inactivity and back when you return, without clearing a manual away status.
  Implementation: Feed compositor-supported idle/resume events into the existing AWAY action; track ownership per network and never infer idle solely from focus. Verify manual away survives.
  Reference: [Lurker auto-away](https://docs.lurker.chat/guide/notifications#auto-away)

- [x] IRCv3 user profiles
  Publish and display nick profile metadata on networks that support it. Currently we fetch channel avatars, not user profiles.
  Implementation: Extend the existing metadata reducer and WHOIS UI for display name, avatar, color and timezone. Require per-network publication consent and use bounded avatar loading; clearing a field reaches peers.
  Reference: [Lurker IRCv3 metadata](https://docs.lurker.chat/IRCV3#people-have-names-and-faces-where-the-network-keeps-them)

- [x] Channel mode lists beyond bans
  Inspect and manage supported ban exceptions, invite exceptions and quiet lists in Channel Tools.
  Implementation: Generalize snapshot queries by list mode and response terminator. Check permissions, interleaved responses and reconnects; never infer a quiet list from nick rank q.
  Reference: [The Lounge invite list](https://github.com/thelounge/thelounge/blob/master/client/components/Special/ListInvites.vue)

- [x] Per-network HTTP CONNECT and SOCKS5
  Route one IRC network through a proxy without sending auxiliary requests directly.
  Implementation: Tunnel beneath NetworkClient TLS/pinning with proxy-side DNS; route or disable corresponding uploads, previews and avatar fetches. Failed proxy auth never falls back to direct.
  Reference: [Halloy proxy settings](https://halloy.chat/configuration/proxy)

- [x] Portable profile directory
  Start or move a separate profile without juggling XDG variables.
  Implementation: Resolve profile-specific config/data/cache before Storage and STS initialization; preserve trust, history and drafts without exporting host keyring secrets. Default profile stays untouched.
  Reference: [Halloy portable mode](https://halloy.chat/guides/portable-mode)

- [x] Zipline uploads
  Select Zipline as a native upload destination.
  Implementation: Add provider-specific authorization and response handling to the existing uploader and review flow. Verify valid share links, upload cancellation and origin-scoped credentials.
  Reference: [Lurker upload providers](https://github.com/amiantos/lurker#features)

- [x] Chibisafe uploads
  Select Chibisafe as a native upload destination.
  Implementation: Add provider-specific authorization and response handling to the existing uploader and review flow. Verify valid share links, upload cancellation and origin-scoped credentials.
  Reference: [Lurker upload providers](https://github.com/amiantos/lurker#features)

- [x] Direct IRC file transfers (DCC)
  Send or receive a file without a web host. The remote peer can learn your IP.
  Implementation: Add active/passive CTCP offers and bounded transfer jobs off the UI thread, with consent, progress, cancel and resume. Reject unsafe paths and do not bypass proxies; verify interoperability with another client.
  Reference: [Lurker DCC](https://docs.lurker.chat/guide/dcc)

# P3: Packaging and specialized interoperability

- [x] Flatpak distribution
  Install on supported Wayland desktops without Nix.
  Implementation: Package the Meson install tree, Noctalia dependencies and desktop assets. Verify install, TLS, clipboard, picker and activation in a clean sandbox; Flathub acceptance is separate.
  Reference: [Halloy Flatpak packaging](https://halloy.chat/installation#flatpak)

- [x] Release check
  Show that a newer release exists and link to it. Do not self-update a package-managed install.
  Implementation: Compare the build version to a trusted release feed and expose a setting. Disabling checks makes no network request; same or older versions do not alert.
  Reference: [Halloy release check](https://halloy.chat/configuration/check-for-update-on-launch)

- [x] Secure DCC file transfers
  Transfer files over TLS with compatible DCC peers. Covers files only, not direct chat. TLS in this dialect does not verify who the remote person is.
  Implementation: Build on Direct IRC file transfers. Negotiate secure file offers explicitly; label the verified transport accurately and never fall back to plaintext. Verify transfers with a compatible peer.
  Reference: [Lurker Secure DCC](https://docs.lurker.chat/guide/dcc#secure-dcc)

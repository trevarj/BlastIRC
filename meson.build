project('blastirc', 'c', 'cpp',
  version: '0.1.0',
  meson_version: '>=1.3.0',
  subproject_dir: 'vendor',
  default_options: ['cpp_std=c++23', 'warning_level=3', 'buildtype=debugoptimized'],
)

fs = import('fs')

if get_option('external_noctalia_ui')
  noctalia_ui_dep = dependency('noctalia-ui', method: 'pkg-config')
  noctalia_ui_codecs_dep = dependency('noctalia-ui-codecs', method: 'pkg-config')
  noctalia_sdk_data = noctalia_ui_dep.get_variable(pkgconfig: 'sdkdatadir')
  noctalia_translations = noctalia_sdk_data / 'translations'
  noctalia_fonts = noctalia_sdk_data / 'fonts'
  noctalia_emoji = [noctalia_sdk_data / 'emoji.json']
  noctalia_license = noctalia_sdk_data / 'LICENSE'
  noctalia_tabler_license = noctalia_fonts / 'tabler-icons-license.txt'
  noctalia_wuffs_licenses = [noctalia_sdk_data / 'wuffs-LICENSE-APACHE', noctalia_sdk_data / 'wuffs-LICENSE-MIT']
else
  noctalia = subproject('noctalia', default_options: ['library_only=true', 'blastirc_ui_profile=true'])
  noctalia_ui_dep = noctalia.get_variable('noctalia_ui_dep')
  noctalia_ui_codecs_dep = noctalia.get_variable('noctalia_ui_codecs_dep')
  noctalia_ui_assets_dir = noctalia.get_variable('noctalia_ui_assets_dir')
  noctalia_source_dir = fs.parent(fs.parent(noctalia_ui_assets_dir))
  noctalia_translations = noctalia_source_dir / 'assets' / 'translations'
  noctalia_fonts = noctalia_ui_assets_dir / 'fonts'
  noctalia_emoji = noctalia.get_variable('noctalia_ui_emoji')
  noctalia_license = noctalia.get_variable('noctalia_ui_license')
  noctalia_tabler_license = noctalia.get_variable('noctalia_ui_tabler_license')
  noctalia_wuffs_licenses = noctalia.get_variable('noctalia_ui_wuffs_licenses')
endif

src_inc = include_directories('src')
openssl_dep = dependency('openssl')
threads_dep = dependency('threads')
curl_dep = dependency('libcurl', version: '>=7.85.0')
webp_dep = dependency('libwebp')
zlib_dep = dependency('zlib')
xml_dep = dependency('libxml-2.0')
mpv_dep = dependency('mpv')
hunspell_dep = dependency('hunspell')
icu_dep = dependency('icu-uc')
pango_dep = dependency('pango')
md4c_dep = dependency('md4c', version: '>=0.5.3')
sqlite_dep = dependency('sqlite3')
toml_dep = dependency('tomlplusplus')
fontconfig_dep = dependency('fontconfig')
sdl_dep = dependency('sdl3')
sdl_mixer_dep = dependency('sdl3-mixer')
glib_dep = dependency('glib-2.0')
gio_dep = dependency('gio-2.0')
secret_dep = dependency('libsecret-1', version: '>=0.19.0')
json_dep = dependency('nlohmann_json')

irc_lib = static_library('blastirc-irc',
  'src/irc/dcc.cpp',
  'src/irc/network.cpp',
  'src/irc/protocol.cpp',
  'src/irc/sts.cpp',
  include_directories: src_inc,
  dependencies: [openssl_dep, threads_dep, glib_dep],
)
irc_dep = declare_dependency(
  link_with: irc_lib,
  include_directories: src_inc,
  dependencies: [openssl_dep, threads_dep, glib_dep],
)
avatar_lib = static_library('blastirc-avatar', 'src/avatar.cpp',
  include_directories: src_inc,
  dependencies: [curl_dep, webp_dep, threads_dep],
)
avatar_dep = declare_dependency(
  link_with: avatar_lib,
  include_directories: src_inc,
  dependencies: [curl_dep, webp_dep, threads_dep],
)
preview_lib = static_library('blastirc-preview', 'src/preview.cpp',
  include_directories: src_inc,
  dependencies: [avatar_dep, curl_dep, webp_dep, xml_dep, json_dep, threads_dep, noctalia_ui_codecs_dep],
)
preview_dep = declare_dependency(
  link_with: preview_lib,
  include_directories: src_inc,
  dependencies: [avatar_dep, curl_dep, webp_dep, xml_dep, json_dep, threads_dep, noctalia_ui_codecs_dep],
)
upload_lib = static_library('blastirc-upload', 'src/upload.cpp', 'src/upload_image.cpp',
  include_directories: src_inc,
  dependencies: [curl_dep, json_dep, threads_dep, webp_dep, zlib_dep, noctalia_ui_codecs_dep],
)
upload_dep = declare_dependency(
  link_with: upload_lib,
  include_directories: src_inc,
  dependencies: [curl_dep, json_dep, threads_dep, webp_dep, zlib_dep, noctalia_ui_codecs_dep],
)
picker_lib = static_library('blastirc-file-picker', 'src/platform/file_picker.cpp',
  include_directories: src_inc,
  dependencies: [gio_dep, threads_dep, upload_dep],
)
picker_dep = declare_dependency(
  link_with: picker_lib,
  include_directories: src_inc,
  dependencies: [gio_dep, threads_dep, upload_dep],
)
storage_deps = [sqlite_dep, toml_dep, upload_dep, glib_dep, gio_dep, secret_dep]
asset_dir = get_option('datadir') / 'blastirc' / 'assets'
app_cpp_args = [
  '-DBLASTIRC_VERSION="' + meson.project_version() + '"',
  '-DBLASTIRC_ASSET_DIR="' + (get_option('prefix') / asset_dir) + '"',
  '-DBLASTIRC_FONT_DIR="' + get_option('font_dir') + '"',
  '-DBLASTIRC_EMOJI_DIR="' + get_option('emoji_dir') + '"',
  '-DBLASTIRC_SPELL_DICT_DIR="' + get_option('dictionary_dir') + '"',
  '-DBLASTIRC_WORDLIST_FILE="' + get_option('wordlist_file') + '"',
]
spell_lib = static_library('blastirc-spellcheck', 'src/spellcheck.cpp',
  include_directories: src_inc,
  dependencies: [hunspell_dep, pango_dep, threads_dep],
  cpp_args: app_cpp_args,
)
spell_dep = declare_dependency(
  link_with: spell_lib,
  include_directories: src_inc,
  dependencies: [hunspell_dep, pango_dep, threads_dep],
)
word_completion_lib = static_library('blastirc-word-completion', 'src/word_completion.cpp',
  include_directories: src_inc,
  dependencies: [threads_dep, gio_dep],
  cpp_args: app_cpp_args,
)
word_completion_dep = declare_dependency(
  link_with: word_completion_lib,
  include_directories: src_inc,
  dependencies: [threads_dep, gio_dep],
)

app_deps = [irc_dep, avatar_dep, preview_dep, picker_dep, spell_dep, word_completion_dep, noctalia_ui_codecs_dep,
  mpv_dep, sdl_dep, sdl_mixer_dep, fontconfig_dep, icu_dep, json_dep, md4c_dep] + storage_deps
application_sources = files('src/application.cpp', 'src/application_history.cpp', 'src/application_dcc.cpp')
app_core_sources = application_sources + files(
  'src/desktop_core.cpp',
  'src/desktop_model.cpp',
  'src/storage.cpp',
  'src/platform/chat_summary.cpp',
  'src/platform/clipboard.cpp',
  'src/ui/ui.cpp',
  'src/ui/mode_line.cpp',
  'src/ui/buffer_chrome.cpp',
  'src/ui/sidebar.cpp',
  'src/ui/dialogs.cpp',
  'src/ui/summary_markdown.cpp',
  'src/ui/summary_pane.cpp',
  'src/ui/workspace.cpp',
  'src/ui/editor.cpp',
  'src/ui/command_completion.cpp',
  'src/ui/emoji.cpp',
  'src/ui/emoji_picker.cpp',
  'src/ui/symbols.cpp',
  'src/ui/message_selection.cpp',
  'src/ui/transcript.cpp',
  'src/ui/chat_games.cpp',
  'src/ui/game_skin.cpp',
  'src/ui/fuse_jump.cpp',
  'src/ui/halfpipe.cpp',
  'src/ui/bmx.cpp',
  'src/ui/doom.cpp',
  'src/games/chat_games.cpp',
  'src/games/glassfall.cpp',
  'src/games/aquarium.cpp',
  'src/games/breakout.cpp',
  'src/games/fuse_jump.cpp',
  'src/games/halfpipe.cpp',
  'src/games/bmx.cpp',
  'src/games/breach.cpp',
  'src/ui/foundry_avatar.cpp',
  'src/ui/media_preview.cpp',
  'src/ui/media_player.cpp',
  'src/ui/presentation.cpp',
  'src/render/graphics.cpp',
  'src/render/aquarium.cpp',
  'src/render/breakout.cpp',
  'src/render/fuse_jump.cpp',
  'src/render/halfpipe.cpp',
  'src/render/bmx.cpp',
  'src/render/breach.cpp',
  'src/theme/theme.cpp',
  'src/fx/effects.cpp',
)
app_core = static_library('blastirc-core', app_core_sources,
  include_directories: src_inc,
  dependencies: app_deps,
  cpp_args: app_cpp_args,
  pic: false,
)

wayland_scanner = find_program('wayland-scanner', native: true)
foreign_toplevel = 'wlr-foreign-toplevel-management-unstable-v1'
foreign_toplevel_xml = meson.project_source_root() / 'vendor/noctalia/protocols' / (foreign_toplevel + '.xml')
# Track the vendored XML without using it as a sandboxed subproject source.
fs.read(foreign_toplevel_xml)
app_protocols = [[foreign_toplevel, foreign_toplevel_xml]]
app_protocol_cpp_args = []
wayland_protocols_dep = dependency('wayland-protocols', method: 'pkg-config', required: false)
if wayland_protocols_dep.found()
  background_effect = 'ext-background-effect-v1'
  background_effect_xml = wayland_protocols_dep.get_variable(pkgconfig: 'pkgdatadir') / 'staging' / 'ext-background-effect' / (background_effect + '.xml')
  if fs.is_file(background_effect_xml)
    app_protocols += [[background_effect, background_effect_xml]]
    app_protocol_cpp_args += ['-DBLASTIRC_HAVE_BACKGROUND_EFFECT']
  endif
  idle_notify = 'ext-idle-notify-v1'
  idle_notify_xml = wayland_protocols_dep.get_variable(pkgconfig: 'pkgdatadir') / 'staging' / 'ext-idle-notify' / (idle_notify + '.xml')
  if fs.is_file(idle_notify_xml)
    app_protocols += [[idle_notify, idle_notify_xml]]
    app_protocol_cpp_args += ['-DBLASTIRC_HAVE_IDLE_NOTIFY']
  endif
endif
app_protocol_sources = []
foreach protocol : app_protocols
  foreach protocol_output : [['client-header', '-client-protocol.h'], ['private-code', '-client-protocol.c']]
    app_protocol_sources += configure_file(
      output: protocol[0] + protocol_output[1],
      command: [wayland_scanner, protocol_output[0], protocol[1], '@OUTPUT@'],
    )
  endforeach
endforeach

executable('blastirc',
  'src/main.cpp',
  'src/platform/window.cpp',
  'src/platform/tray.cpp',
  'src/platform/activity.cpp',
  'src/platform/desktop_services.cpp',
  'src/platform/capture.cpp',
  app_protocol_sources,
  include_directories: src_inc,
  dependencies: app_deps + [gio_dep, curl_dep, json_dep],
  link_whole: app_core,
  cpp_args: app_cpp_args + app_protocol_cpp_args,
  install: true,
)

if get_option('tests')
  check_args = ['-UNDEBUG']
  desktop_services_check = executable('blastirc-desktop-services-check',
    'tests/desktop_services_check.cpp', 'src/platform/desktop_services.cpp', 'src/platform/activity.cpp',
    dependencies: [irc_dep, gio_dep, curl_dep, json_dep],
    cpp_args: check_args + app_cpp_args)
  test('desktop_services', desktop_services_check, timeout: 8)
  chat_summary_check = executable('blastirc-chat-summary-check',
    'tests/chat_summary_check.cpp', 'src/platform/chat_summary.cpp',
    include_directories: src_inc,
    dependencies: [gio_dep, json_dep, threads_dep],
    cpp_args: check_args + app_cpp_args)
  test('chat_summary', chat_summary_check, timeout: 10)
  check_driver_options = get_option('optimization') in ['2', '3'] ? ['optimization=1'] : []
  protocol_check = executable('blastirc-protocol-check', 'src/irc/core_check.cpp',
    dependencies: irc_dep, cpp_args: check_args)
  test('protocol', protocol_check)

  network_check = executable('blastirc-network-check', 'tests/network_check.cpp',
    dependencies: [irc_dep, avatar_dep], cpp_args: check_args)
  test('network', network_check, timeout: 180)
  test('soju-wire', network_check, args: ['--soju'])
  test('tls-pin', network_check, args: ['--tls-pin'])
  test('proxy-wire', network_check, args: ['--proxy'])
  test('channel-replies', network_check, args: ['--channel-replies'])
  test('presence-wire', network_check, args: ['--presence'])

  avatar_check = executable('blastirc-avatar-check', 'tests/avatar_check.cpp',
    dependencies: avatar_dep, cpp_args: check_args)
  test('avatar', avatar_check)

  foundry_avatar_check = executable('blastirc-foundry-avatar-check',
    'tests/foundry_avatar_check.cpp', 'src/ui/foundry_avatar.cpp',
    include_directories: src_inc,
    dependencies: [noctalia_ui_codecs_dep, openssl_dep],
    cpp_args: check_args)
  test('foundry_avatar', foundry_avatar_check)

  preview_check = executable('blastirc-preview-check', 'tests/preview_check.cpp',
    dependencies: [preview_dep, openssl_dep], cpp_args: check_args)
  test('preview', preview_check)

  spellcheck_check = executable('blastirc-spellcheck-check', 'tests/spellcheck_check.cpp',
    dependencies: spell_dep, cpp_args: check_args + app_cpp_args)
  test('spellcheck', spellcheck_check)

  word_completion_check = executable('blastirc-word-completion-check', 'tests/word_completion_check.cpp',
    dependencies: word_completion_dep, cpp_args: check_args + app_cpp_args)
  test('word_completion', word_completion_check)

  symbols_check = executable('blastirc-symbols-check', 'tests/symbols_check.cpp', 'src/ui/symbols.cpp',
    include_directories: src_inc, dependencies: [noctalia_ui_dep, icu_dep], cpp_args: check_args)
  test('symbol_search', symbols_check)

  media_player_check = executable('blastirc-media-player-check',
    'tests/media_player_check.cpp', 'src/ui/media_player.cpp',
    dependencies: [preview_dep, mpv_dep], cpp_args: check_args)
  test('media_player', media_player_check)

  upload_check = executable('blastirc-upload-check', 'tests/upload_check.cpp',
    dependencies: [upload_dep, openssl_dep], cpp_args: check_args)
  test('upload', upload_check)

  dcc_check = executable('blastirc-dcc-check', 'tests/dcc_check.cpp',
    dependencies: [irc_dep, upload_dep], cpp_args: check_args)
  test('dcc', dcc_check)

  ui_check = executable('blastirc-ui-check', 'src/ui/logic_check.cpp',
    include_directories: src_inc, dependencies: [irc_dep, glib_dep], cpp_args: check_args)
  test('workspace_logic', ui_check)

  workspace_check = executable('blastirc-workspace-check',
    'tests/workspace_check.cpp', 'src/ui/workspace.cpp',
    dependencies: [irc_dep, glib_dep], cpp_args: check_args)
  test('workspace_check', workspace_check)

  native_input_check = executable('blastirc-native-input-check', 'tests/native_input_check.cpp',
    include_directories: src_inc, dependencies: noctalia_ui_dep, cpp_args: check_args)
  test('native_input_check', native_input_check)

  clipboard_check = executable('blastirc-clipboard-check', 'tests/clipboard_check.cpp',
    include_directories: src_inc, dependencies: noctalia_ui_dep, cpp_args: check_args)
  test('clipboard_check', clipboard_check)

  native_style_check = executable('blastirc-native-style-check', 'tests/native_style_check.cpp',
    include_directories: src_inc, dependencies: noctalia_ui_dep, cpp_args: check_args)
  test('native_style_check', native_style_check)

  cursor_check = executable('blastirc-cursor-check', 'tests/cursor_check.cpp',
    include_directories: src_inc, dependencies: noctalia_ui_dep, cpp_args: check_args)
  test('cursor_check', cursor_check)

  native_theme_check = executable('blastirc-native-theme-check',
    'tests/native_theme_check.cpp', 'src/theme/theme.cpp', 'src/ui/presentation.cpp',
    include_directories: src_inc, dependencies: [noctalia_ui_dep, toml_dep],
    cpp_args: check_args)
  test('native_theme_check', native_theme_check)

  native_ui_deps = app_deps + [openssl_dep]
  native_ui_core = app_core
  if get_option('b_ndebug') != 'false' or not meson.get_compiler('cpp').compiles(
      '''
      #include <cassert>
      #ifdef NDEBUG
      #error Application assertions are disabled
      #endif
      int main() { return 0; }
      ''',
      args: get_option('cpp_args') + app_cpp_args,
      include_directories: src_inc,
      name: 'application core assertions enabled')
    native_ui_core = static_library('blastirc-native-ui-core', app_core_sources,
      include_directories: src_inc,
      dependencies: native_ui_deps,
      cpp_args: check_args + app_cpp_args,
      pic: false,
    )
  endif

  native_ui_check = executable('blastirc-native-ui-check',
    'tests/native_rename_check.cpp', 'tests/composer_check.cpp', 'tests/emoji_check.cpp',
    'tests/settings_check.cpp', 'tests/transcript_check.cpp',
    'tests/ui_integration_check.cpp',
    'tests/media_preview_check.cpp',
    include_directories: src_inc,
    dependencies: native_ui_deps,
    link_whole: native_ui_core,
    override_options: check_driver_options,
    cpp_args: check_args + app_cpp_args + [
      '-DBLASTIRC_TEST_SHELL="' + find_program('sh').full_path() + '"',
    ])
  python_test = import('python').find_installation('python3', modules: ['dbus_next'])
  keyring_fixture = files('tests/secret_service_fixture.py')
  test('native_rename_check', native_ui_check, args: ['rename'])
  test('native_composer_check', native_ui_check, args: ['composer'])
  chat_games_check = executable('blastirc-chat-games-check',
    'tests/chat_games_check.cpp', 'src/games/chat_games.cpp', 'src/games/glassfall.cpp',
    include_directories: src_inc, override_options: check_driver_options, cpp_args: check_args)
  test('chat_games', chat_games_check)
  aquarium_check = executable('blastirc-aquarium-check',
    'tests/aquarium_check.cpp', 'src/games/aquarium.cpp', 'src/games/glassfall.cpp',
    include_directories: src_inc, override_options: check_driver_options, cpp_args: check_args)
  test('aquarium', aquarium_check)
  breakout_check = executable('blastirc-breakout-check',
    'tests/breakout_check.cpp', 'src/games/breakout.cpp',
    include_directories: src_inc, override_options: check_driver_options, cpp_args: check_args)
  test('breakout', breakout_check)
  fuse_jump_check = executable('blastirc-fuse-jump-check',
    'tests/fuse_jump_check.cpp', 'src/games/fuse_jump.cpp',
    include_directories: src_inc, override_options: check_driver_options, cpp_args: check_args)
  test('fuse_jump', fuse_jump_check)
  halfpipe_check = executable('blastirc-halfpipe-check',
    'tests/halfpipe_check.cpp', 'src/games/halfpipe.cpp',
    include_directories: src_inc, override_options: check_driver_options, cpp_args: check_args)
  test('halfpipe', halfpipe_check)
  test('native_halfpipe_check', native_ui_check, args: ['halfpipe'])
  bmx_check = executable('blastirc-bmx-check',
    'tests/bmx_check.cpp', 'src/games/bmx.cpp',
    include_directories: src_inc, override_options: check_driver_options, cpp_args: check_args)
  test('bmx', bmx_check)
  test('native_bmx_check', native_ui_check, args: ['bmx'])
  breach_check = executable('blastirc-breach-check',
    'tests/breach_check.cpp', 'src/games/breach.cpp',
    include_directories: src_inc, override_options: check_driver_options, cpp_args: check_args)
  test('breach', breach_check)
  test('native_doom_check', native_ui_check, args: ['doom'])
  test('native_furnace_check', native_ui_check, args: ['furnace'])
  test('native_palette_check', native_ui_check, args: ['palette'])
  test('native_settings_check', python_test, args: keyring_fixture + [native_ui_check, 'settings'])
  test('native_transcript_check', native_ui_check, args: ['transcript'])
  test('native_shell_check', python_test, args: keyring_fixture + [native_ui_check, 'shell'], timeout: 120)
  test('native_sidebar_check', native_ui_check, args: ['sidebar'])
  test('native_channel_tools', native_ui_check, args: ['channels'])
  test('native_dcc_check', native_ui_check, args: ['dcc-ui'])
  test('native_chat_summary_check', native_ui_check, args: ['chat-summary-ui'])
  test('chat_summary_history', native_ui_check, args: ['chat-summary-history'])
  test('native_media_preview_check', native_ui_check, args: ['media-preview'],
    env: ['ALSOFT_DRIVERS=null'])

  storage_check = executable('blastirc-storage-check',
    'tests/storage_check.cpp',
    objects: native_ui_core.extract_objects('src/storage.cpp'),
    override_options: check_driver_options,
    include_directories: src_inc, dependencies: [irc_dep] + storage_deps, cpp_args: check_args)
  test('storage', python_test, args: keyring_fixture + [storage_check])
  test('storage_history_anchor', storage_check, args: ['--history-anchor'])
  test('storage_outbox', storage_check, args: ['--outbox'])
  test('fool_storage', storage_check, args: ['--fool-rules'])
  test('chat_summary_storage', storage_check, args: ['--chat-summary'])
  test('credentials', python_test, args: keyring_fixture + [storage_check, '--keyring'])

  fx_check = executable('blastirc-fx-check', 'tests/fx_check.cpp', cpp_args: check_args)
  test('effects_envelopes', fx_check)

  fx_integration_check = executable('blastirc-fx-integration-check',
    'tests/fx_check.cpp', 'src/render/graphics.cpp', 'src/theme/theme.cpp',
    'src/ui/presentation.cpp',
    include_directories: src_inc,
    dependencies: [noctalia_ui_codecs_dep, sdl_dep, sdl_mixer_dep,
      fontconfig_dep, toml_dep],
    cpp_args: check_args + app_cpp_args + ['-DBLASTIRC_FX_INTEGRATION'])
  test('effects_headless_integration', fx_integration_check, workdir: meson.project_source_root())

  application_check = executable('blastirc-application-check',
    'tests/application_regression.cpp',
    objects: native_ui_core.extract_objects(application_sources + files('src/storage.cpp')),
    override_options: check_driver_options,
    include_directories: src_inc, dependencies: [irc_dep, avatar_dep] + storage_deps,
    cpp_args: check_args)
  test('application', python_test, args: keyring_fixture + [application_check])
  test('application_sidebar_check', application_check, env: ['BLAST_TEST_SIDEBAR=1'])
  test('attention', application_check, env: ['BLAST_TEST_ATTENTION=1'])
  test('desktop_application', application_check, env: ['BLAST_TEST_DESKTOP=1'], timeout: 8)
  test('presence-reducer', application_check, env: ['BLAST_TEST_PRESENCE=1'])
  test('chat_collections', application_check, env: ['BLAST_TEST_COLLECTIONS=1'])
  test('composer_wire', application_check, env: ['BLAST_TEST_COMPOSER_WIRE=1'])
  test('history_echo', application_check, env: ['BLAST_TEST_HISTORY_ECHO=1'])
  test('application_history_anchor', application_check, env: ['BLAST_TEST_HISTORY_ANCHOR=1'])
  test('channel_reducer', application_check, env: ['BLAST_TEST_CHANNELS=1'])
  test('dcc_application', application_check, env: ['BLAST_TEST_DCC=1'])

  executable('blastirc-network-probe', 'tests/integration/network_probe.cpp',
    include_directories: src_inc, dependencies: irc_dep, cpp_args: check_args)
endif

# The SDK requires the real English catalog before accepting an application bundle.
source_assets = meson.project_source_root() / 'assets'
asset_subdirs = [
  noctalia_translations,
  noctalia_fonts,
  source_assets / 'face-font',
  source_assets / 'games',
  source_assets / 'lucide',
  source_assets / 'sfx',
]
app_icon = files('assets/icon.png')
asset_files = noctalia_emoji + app_icon + files('assets/action-star.svg', 'assets/tray-icon.png')
foreach bundle_dir : asset_subdirs
  install_subdir(bundle_dir, install_dir: asset_dir)
endforeach
install_data(asset_files, install_dir: asset_dir)
install_data('assets/foundry/atlas.png', install_dir: asset_dir / 'foundry')
install_data(app_icon,
  install_dir: get_option('datadir') / 'icons' / 'hicolor' / '512x512' / 'apps',
  rename: 'io.github.trevarj.blastirc.png')
install_subdir('noctalia-template', install_dir: get_option('datadir') / 'blastirc')
install_data('packaging/io.github.trevarj.blastirc.desktop',
  install_dir: get_option('datadir') / 'applications')
install_data('packaging/io.github.trevarj.blastirc.metainfo.xml',
  install_dir: get_option('datadir') / 'metainfo')

license_dir = get_option('datadir') / 'licenses' / 'blastirc'
install_data('LICENSE', install_dir: license_dir)
install_data('assets/asciilib-LICENSE.txt', install_dir: license_dir)
install_data('assets/face-font/OFL.txt', install_dir: license_dir, rename: 'blastirc-faces-OFL.txt')
install_data('assets/lucide/LICENSE', install_dir: license_dir, rename: 'lucide-LICENSE')
install_data('assets/sfx/LICENSE', install_dir: license_dir, rename: 'sfx-LICENSE')
install_data(noctalia_license, install_dir: license_dir, rename: 'noctalia-ui-LICENSE.txt')
install_data(noctalia_tabler_license, install_dir: license_dir)
install_data(noctalia_wuffs_licenses,
  install_dir: license_dir, rename: ['wuffs-LICENSE-APACHE', 'wuffs-LICENSE-MIT'])

# Keep uninstalled binaries on the same real asset bundle as installed binaries.
build_assets = meson.project_build_root() / 'assets'
run_command('mkdir', '-p', build_assets, check: true)
foreach asset : asset_subdirs + asset_files + [source_assets / 'foundry']
  run_command('ln', '-sfn', asset, build_assets, check: true)
endforeach

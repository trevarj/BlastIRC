{
  description = "BlastIRC native Wayland IRCv3 desktop client";
  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  outputs =
    { self, nixpkgs }:
    let
      system = "x86_64-linux";
      pkgs = import nixpkgs { inherit system; };
      blenderMcpPython = pkgs.python3.withPackages (ps: [ ps.mcp ]);
      wordfreqSource = pkgs.python3Packages.wordfreq.src;
      wordfreqDataLicense = pkgs.fetchurl {
        url = "https://creativecommons.org/licenses/by-sa/4.0/legalcode.txt";
        hash = "sha256-KKlSnH0LtNxR9L9cEWo9Fu8kegUvdZFGZ2jd9WP9HPU=";
      };
      completionWordlist =
        pkgs.runCommand "blastirc-wordfreq-en-small"
          {
            nativeBuildInputs = [ (pkgs.python3.withPackages (ps: [ ps.msgpack ])) ];
            meta.license = pkgs.lib.licenses.cc-by-sa-40;
          }
          ''
            mkdir -p "$out/share/dict" "$out/share/licenses/wordfreq"
            python - "${wordfreqSource}/wordfreq/data/small_en.msgpack.gz" \
              "$out/share/dict/wordfreq-en-small.tsv" <<'PY'
            import gzip
            import sys
            import msgpack

            with gzip.open(sys.argv[1], "rb") as source:
                data = msgpack.load(source, raw=False)
            if not isinstance(data, list) or not data or data[0] != {"format": "cB", "version": 1}:
                raise ValueError("Unexpected wordfreq cBpack header")
            with open(sys.argv[2], "w", encoding="utf-8", newline="\n") as output:
                for frequency_bin, words in enumerate(data[1:]):
                    if not isinstance(words, list):
                        raise ValueError("Unexpected wordfreq frequency bucket")
                    for word in words:
                        if not isinstance(word, str) or not word or any(c in word for c in "\t\r\n\0"):
                            raise ValueError("Word cannot be represented in frequency TSV")
                        output.write(f"{word}\t{frequency_bin}\n")
            PY
            install -m644 "${wordfreqSource}/NOTICE.md" "$out/share/licenses/wordfreq/NOTICE.md"
            install -m644 "${wordfreqSource}/LICENSE.txt" "$out/share/licenses/wordfreq/LICENSE.txt"
            install -m644 "${wordfreqDataLicense}" "$out/share/licenses/wordfreq/CC-BY-SA-4.0.txt"
            cat > "$out/share/licenses/wordfreq/BLASTIRC-CONVERSION.txt" <<'NOTICE'
            BlastIRC English small frequency prior
            Source: wordfreq 3.2.0 by Robyn Speer, copyright 2022 Robyn Speer.
            https://github.com/rspeer/wordfreq/tree/912caf64b657478d1dff1138efdc078947d54bb1
            Data attribution includes Marc Brysbaert et al., creators of the freely
            available SUBTLEX lists; see the complete upstream NOTICE.md for all sources.
            Conversion by BlastIRC: gzip-decompress wordfreq/data/small_en.msgpack.gz,
            decode MessagePack, validate the cBpack format=cB/version=1 header, and
            emit every token in original bucket/token order as UTF-8 token TAB bin LF.
            Bin is the zero-based bucket index after the header; probability is
            10^(-bin/100). No tokens are filtered or normalized during conversion.
            The converted dataset, including any adaptation, is licensed CC BY-SA 4.0:
            https://creativecommons.org/licenses/by-sa/4.0/
            See CC-BY-SA-4.0.txt. The upstream LICENSE.txt applies to upstream code only.
            BlastIRC application code remains MIT; the data is a separate aggregate.
            NOTICE
          '';
      uiDependencies = with pkgs; [
        wayland
        libglvnd
        freetype
        fontconfig
        cairo
        pango
        harfbuzz
        libxkbcommon
        glib
        nlohmann_json
        librsvg
        libwebp
        zlib
        libjxl
      ];
      uiBuildInputs = [
        pkgs.wayland-protocols
        pkgs.stb
      ];
      appDependencies = with pkgs; [
        sdl3
        sdl3-mixer
        openssl
        curl
        sqlite
        tomlplusplus
        libsecret
        libxml2
        md4c
        mpv-unwrapped
        hunspell
        icu
      ];
      appFonts = pkgs.symlinkJoin {
        name = "blastirc-fonts";
        paths = with pkgs; [
          geist-font
          inter
          jetbrains-mono
          nerd-fonts.jetbrains-mono
        ];
      };
      fallbackFonts = pkgs.makeFontsConf {
        includes = [ "${pkgs.fontconfig.out}/etc/fonts/conf.d" ];
        impureFontDirectories = [ ];
        fontDirectories = [
          "${pkgs.dejavu_fonts}/share/fonts"
          "${appFonts}/share/fonts"
        ];
      };
      screenshotFonts = pkgs.makeFontsConf {
        includes = [ "${pkgs.fontconfig.out}/etc/fonts/conf.d" ];
        impureFontDirectories = [ ];
        fontDirectories = with pkgs; [
          "${dejavu_fonts}/share/fonts"
          "${appFonts}/share/fonts"
          "${iosevka-bin}/share/fonts"
          "${noto-fonts-color-emoji}/share/fonts"
          "${ibm-plex.sans}/share/fonts"
          "${source-sans}/share/fonts"
          "${source-serif}/share/fonts"
        ];
      };
      nativeTools = with pkgs; [
        meson
        ninja
        pkg-config
      ];
      releaseStdenv = pkgs.clangStdenv;
      noctaliaUiSdk = releaseStdenv.mkDerivation {
        pname = "blastirc-noctalia-ui-sdk";
        version = pkgs.lib.removeSuffix "\n" (builtins.readFile ./vendor/noctalia/VERSION);
        src = pkgs.lib.fileset.toSource {
          root = ./vendor/noctalia;
          fileset = pkgs.lib.fileset.unions [
            ./vendor/noctalia/meson.build
            ./vendor/noctalia/meson_options.txt
            ./vendor/noctalia/VERSION
            ./vendor/noctalia/LICENSE
            ./vendor/noctalia/lib
            ./vendor/noctalia/assets/translations
            ./vendor/noctalia/assets/emoji.json
          ];
        };
        nativeBuildInputs = nativeTools ++ [ pkgs.wayland-scanner ];
        buildInputs = uiBuildInputs;
        propagatedBuildInputs = uiDependencies;
        mesonBuildType = "release";
        mesonFlags = [
          "-Dlibrary_only=true"
          "-Dblastirc_ui_profile=true"
        ];
      };
      appCheckSources = pkgs.lib.fileset.unions [
        ./src/irc/core_check.cpp
        ./src/ui/logic_check.cpp
      ];
      appSources = pkgs.lib.fileset.unions [
        (pkgs.lib.fileset.difference ./src appCheckSources)
        ./meson.build
        ./meson.options
        ./LICENSE
        ./assets/action-star.svg
        ./assets/asciilib-LICENSE.txt
        ./assets/face-font
        ./assets/foundry/atlas.png
        ./assets/games
        ./assets/icon.png
        ./assets/lucide
        ./assets/sfx
        ./assets/tray-icon.png
        ./noctalia-template
        ./packaging/io.github.trevarj.blastirc.desktop
        ./packaging/io.github.trevarj.blastirc.metainfo.xml
        ./vendor/noctalia/protocols/wlr-foreign-toplevel-management-unstable-v1.xml
      ];
      blastirc = releaseStdenv.mkDerivation {
        pname = "blastirc";
        version = "0.1.0";
        meta.license = with pkgs.lib.licenses; [
          mit
          cc-by-sa-40
          ofl
        ];
        src = pkgs.lib.fileset.toSource {
          root = ./.;
          fileset = appSources;
        };
        nativeBuildInputs =
          nativeTools
          ++ (with pkgs; [
            makeWrapper
            autoAddDriverRunpath
            wayland-scanner
          ]);
        buildInputs = appDependencies ++ [
          noctaliaUiSdk
          pkgs.wayland-protocols
        ];
        mesonBuildType = "release";
        mesonFlags = [
          "-Dexternal_noctalia_ui=true"
          "-Dfont_dir=${appFonts}/share/fonts"
          "-Demoji_dir=${pkgs.noto-fonts-color-emoji}/share/fonts"
          "-Ddictionary_dir=${pkgs.hunspellDicts.en_US}/share/hunspell"
          "-Dwordlist_file=${completionWordlist}/share/dict/wordfreq-en-small.tsv"
        ];
        postInstall = ''
          install -Dm644 ${pkgs.hunspellDicts.en_US}/share/doc/hunspell-dict-en-us-wordlist.txt \
            $out/share/licenses/blastirc/hunspell-en_US-README.txt
          mkdir -p "$out/share/licenses/blastirc"
          cp -r ${completionWordlist}/share/licenses/wordfreq "$out/share/licenses/blastirc/wordfreq"
        '';
        postFixup = ''
          wrapProgram $out/bin/blastirc \
            --run 'if [[ ! -v FONTCONFIG_FILE && ! -v FONTCONFIG_PATH && ! -v FONTCONFIG_SYSROOT && ! -r /etc/fonts/fonts.conf ]]; then export FONTCONFIG_FILE=${fallbackFonts}; fi' \
            --prefix LD_LIBRARY_PATH : ${pkgs.lib.makeLibraryPath [ pkgs.libheif ]} \
            --set-default XDG_DATA_DIRS /usr/local/share:/usr/share \
            --suffix XDG_DATA_DIRS : ${pkgs.shared-mime-info}/share
          substituteInPlace $out/share/blastirc/noctalia-template/apply.sh \
            --replace-fail 'pkill -USR1' '${pkgs.procps}/bin/pkill -USR1' \
            --replace-fail '$(id -u)' '$(${pkgs.coreutils}/bin/id -u)'
          substituteInPlace $out/share/blastirc/noctalia-template/undo.sh \
            --replace-fail 'rm -f' '${pkgs.coreutils}/bin/rm -f' \
            --replace-fail 'dirname --' '${pkgs.coreutils}/bin/dirname --'
        '';
      };
    in
    {
      packages.${system} = {
        default = blastirc;
        noctalia-ui-sdk = noctaliaUiSdk;
      };
      apps.${system} = {
        blender-mcp = {
          type = "app";
          program = pkgs.lib.getExe (
            pkgs.writeShellApplication {
              name = "blastirc-blender-mcp";
              text = ''
                if [[ ! -f flake.nix || ! -f tools/blender-mcp.py || ! -f tools/blender-mcp-scene.py ]]; then
                  echo "Run the Blender MCP server from the BlastIRC checkout." >&2
                  exit 1
                fi
                exec ${pkgs.lib.getExe blenderMcpPython} tools/blender-mcp.py "$@" \
                  --blender ${pkgs.lib.getExe pkgs.blender} \
                  --sandbox ${pkgs.lib.getExe pkgs.bubblewrap}
              '';
            }
          );
        };
        install-dev = {
          type = "app";
          program = pkgs.lib.getExe (
            pkgs.writeShellApplication {
              name = "blastirc-install-dev";
              runtimeInputs = [
                pkgs.coreutils
                (pkgs.python3.withPackages (ps: [ ps.tomlkit ]))
              ];
              text = ''
                if [[ ! -f flake.nix || ! -f packaging/run-dev.sh || ! -f packaging/install-dev.py ]]; then
                  echo "Run this command from the BlastIRC checkout." >&2
                  exit 1
                fi
                mkdir -p .cache
                nix develop --profile .cache/blastirc-dev-env -c bash packaging/run-dev.sh --build-only
                exec python3 packaging/install-dev.py
              '';
            }
          );
        };
      };
      checks.${system}.regression = blastirc.overrideAttrs (old: {
        src = pkgs.lib.fileset.toSource {
          root = ./.;
          fileset = pkgs.lib.fileset.unions [
            appSources
            appCheckSources
            (pkgs.lib.fileset.fileFilter (file: file.hasExt "cpp" || file.hasExt "hpp") ./tests)
            ./tests/secret_service_fixture.py
          ];
        };
        mesonFlags = old.mesonFlags ++ [ "-Dtests=true" ];
        nativeCheckInputs = (old.nativeCheckInputs or [ ]) ++ [
          pkgs.dbus
          (pkgs.python3.withPackages (ps: [ ps.dbus-next ]))
        ];
        doCheck = true;
        preCheck = ''
          export XDG_CACHE_HOME="$TMPDIR/blastirc-test-cache"
          export XDG_CONFIG_HOME="$TMPDIR/blastirc-test-config"
          export XDG_DATA_HOME="$TMPDIR/blastirc-test-data"
          mkdir -m 700 -p "$XDG_CACHE_HOME" "$XDG_CONFIG_HOME" "$XDG_DATA_HOME"
          export FONTCONFIG_FILE="${fallbackFonts}"
        '';
      });
      devShells.${system} = {
        blender = pkgs.mkShellNoCC {
          packages = [
            pkgs.blender
            pkgs.bubblewrap
            blenderMcpPython
          ];
        };
        flatpak = pkgs.mkShellNoCC {
          packages = with pkgs; [
            flatpak
            flatpak-builder
            appstream
          ];
        };
        icon-studio = pkgs.mkShellNoCC {
          packages = [
            (pkgs.python3.withPackages (ps: [
              ps.pillow
              ps.fonttools
            ]))
            pkgs.librsvg
          ];
        };
        default = pkgs.mkShell {
          buildInputs = appDependencies ++ uiDependencies ++ uiBuildInputs;
          packages =
            nativeTools
            ++ (with pkgs; [
              wayland-scanner
              gdb
              clang-tools
              nixfmt
              procps
              nodejs
              ffmpeg
              dbus
              (python3.withPackages (ps: [ ps.dbus-next ]))
            ]);
          BLASTIRC_FONT_DIR = "${appFonts}/share/fonts";
          BLASTIRC_EMOJI_DIR = "${pkgs.noto-fonts-color-emoji}/share/fonts";
          BLASTIRC_SPELL_DICT_DIR = "${pkgs.hunspellDicts.en_US}/share/hunspell";
          BLASTIRC_WORDLIST_FILE = "${completionWordlist}/share/dict/wordfreq-en-small.tsv";
          LD_LIBRARY_PATH = pkgs.lib.makeLibraryPath [ pkgs.libheif ];
          shellHook = ''
            printf '%s\n' \
              'Configure: meson setup build-native --wrap-mode=nodownload -Dfont_dir="$BLASTIRC_FONT_DIR" -Demoji_dir="$BLASTIRC_EMOJI_DIR" -Ddictionary_dir="$BLASTIRC_SPELL_DICT_DIR" -Dwordlist_file="$BLASTIRC_WORDLIST_FILE"' \
              'Build: meson compile -C build-native' \
              'Checks: nix flake check (or meson setup --reconfigure build-native -Dtests=true before meson test)' \
              'Package: nix build .#default' \
              'System smoke tests: nix develop .#smoke'
          '';
        };
        smoke = pkgs.mkShellNoCC {
          packages = with pkgs; [
            pkg-config
            wayland
            libxkbcommon
            glib
            openssl
            fontconfig
            soju
            znc
            ergochat
            (python3.withPackages (ps: [
              ps.pillow
              ps.dbus-next
            ]))
            tesseract
            ffmpeg
            sway
            wtype
            wl-clipboard
            grim
            dbus
            xdg-desktop-portal
            xdg-desktop-portal-gtk
          ];
          BLASTIRC_SCREENSHOT_FONTCONFIG = "${screenshotFonts}";
          BLASTIRC_PORTAL = "${pkgs.xdg-desktop-portal}/libexec/xdg-desktop-portal";
          BLASTIRC_PORTAL_BACKEND = "${pkgs.xdg-desktop-portal-gtk}/libexec/xdg-desktop-portal-gtk";
          BLASTIRC_PORTAL_BACKEND_DIR = "${pkgs.xdg-desktop-portal-gtk}/share/xdg-desktop-portal/portals";
          XDG_DATA_DIRS = "${pkgs.shared-mime-info}/share";
          OMP_THREAD_LIMIT = "1";
          LD_LIBRARY_PATH = pkgs.lib.makeLibraryPath [ pkgs.libheif ];
        };
      };
    };
}

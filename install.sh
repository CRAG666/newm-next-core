#!/usr/bin/env bash
# Installs newm for the current user, started by install.sh of newm-next-py or newm-next-lua. See --help, or just run it and
# answer the questions.
set -euo pipefail

CONF=${XDG_CONFIG_HOME:-$HOME/.config}/newm
BIN=$HOME/.local/bin
MARK="Installed by newm's install.sh"
TERMINALS=(foot alacritty kitty wezterm ghostty)

usage() {
    cat <<EOF
Usage: ./install.sh [install|update|uninstall] [options]

  --terminal NAME        ${TERMINALS[*]}, or any command supporting -e
  --keyboard LAYOUT      qwerty (default), azerty, or an xkb layout like de or us:intl
  --shell | --no-shell   with or without newm-next-shell (bar, launcher, notifications, lock screen), which has to be next to
                         newm-next-core or in \$NEWM_SHELL
  --config keep|new      what to do with an existing configuration (new: a backup is made)
  --skip-packages        do not install system packages
  --no-session           do not add newm to the login screen
  -y, --yes              ask nothing, use defaults for whatever is not given

Everything goes to $DATA, except for the commands in $BIN,
the configuration in $CONF and the entry of the login screen.
EOF
}

if [ -t 1 ]; then B=$'\e[1m' D=$'\e[2m' C=$'\e[36m' R=$'\e[31m' Y=$'\e[33m' N=$'\e[0m'; else B='' D='' C='' R='' Y='' N=''; fi
step() { echo "${C}::${N} ${B}$*${N}"; }
warn() { echo "${Y}!${N} $*" >&2; }
die() { echo "${R}Error:${N} $*" >&2; exit 1; }
as_root() {
    if command -v sudo > /dev/null; then sudo "$@"
    elif command -v doas > /dev/null; then doas "$@"
    else die "Neither sudo nor doas found, cannot run: $*"; fi
}
logged() {
    if ! "$@" >> "$LOG" 2>&1; then
        tail -n 25 "$LOG" >&2
        die "Failed: $* - the full log is in $LOG"
    fi
}

# ask VARIABLE question default choice... - a choice is "value|description"
ask() {
    local var=$1 question=$2 default=$3 i answer choice; shift 3
    echo; echo "${B}$question${N}"
    i=0
    for choice; do
        i=$((i + 1))
        printf '  %s) %-11s %s%s%s\n' "$i" "${choice%%|*}" "$D" "${choice#*|}" "$N"
    done
    while true; do
        read -rp "${C}>${N} [$default] " answer < /dev/tty || die "Cancelled"
        answer=${answer:-$default}
        if [[ $answer =~ ^[0-9]+$ ]] && ((answer >= 1 && answer <= $#)); then answer=${!answer}; answer=${answer%%|*}; fi
        for choice; do [ "$answer" = "${choice%%|*}" ] && { printf -v "$var" %s "$answer"; return; }; done
        echo "Please answer with one of the numbers or names above"
    done
}
ask_text() {
    local answer
    read -rp "$2 " answer < /dev/tty || die "Cancelled"
    [ -n "$answer" ] || die "Nothing given"
    printf -v "$1" %s "$answer"
}

load_distro() {
    local ids id
    ids=$(. /etc/os-release && echo "${ID:-} ${ID_LIKE:-}")
    for id in $ids; do
        [ -f "$SRC/installer/distros/$id.sh" ] || continue
        # shellcheck source=installer/distros/arch.sh
        . "$SRC/installer/distros/$id.sh"
        return
    done
    die "There is no package list for your distribution (${ids:-unknown}) yet, so far there are: $(basename -s .sh -a "$SRC"/installer/distros/*.sh | xargs)
You can install the packages listed in installer/distros/arch.sh yourself and use --skip-packages."
}

# How to run a command in a terminal
terminal_run() {
    case $1 in
    foot | kitty) echo "$1" ;;
    wezterm) echo "wezterm start --always-new-process --" ;;
    ghostty) echo "ghostty --gtk-single-instance=false -e" ;;
    *) echo "$1 -e" ;;
    esac
}

# Without the shell the lock screen runs in a terminal. Not every one is suitable: newm recognizes it by its pid, and it has to
# get the keyboard while locked (ghostty does not) - nobody wants to find out in front of a locked screen
panel_terminal() {
    case $TERMINAL in
    foot | alacritty | kitty | wezterm) echo "$TERMINAL" ;;
    *) echo foot ;;
    esac
}

choose() {
    local t list=()
    if [ -z "$TERMINAL" ]; then
        TERMINAL=foot
        for t in "${TERMINALS[@]}"; do
            list+=("$t|$(command -v "$t" > /dev/null && echo "already installed" || true)")
        done
        list+=("other|give a command")
        if [ -z "$YES" ]; then ask TERMINAL "Which terminal?" foot "${list[@]}"; fi
        if [ "$TERMINAL" = other ]; then ask_text TERMINAL "Command (it has to support -e):"; fi
    fi
    if [ -z "$KEYBOARD" ]; then
        KEYBOARD=qwerty
        if [ -z "$YES" ]; then ask KEYBOARD "Which keyboard?" qwerty "qwerty|" "azerty|" "other|give an xkb layout"; fi
        if [ "$KEYBOARD" = other ]; then ask_text KEYBOARD "Layout, optionally with a variant (e.g. de, us:intl):"; fi
    fi
    if [ -z "$SHELL_UI" ]; then
        SHELL_UI=no
        if [ -f "$SHELL_SRC/shell.qml" ]; then SHELL_UI=yes; fi
        if [ -z "$YES" ] && [ "$SHELL_UI" = yes ]; then ask SHELL_UI "Install the desktop shell?" yes "yes|bar, launcher, notifications, quick settings, lock screen" \
            "no|only what comes with newm: simple bars, launcher and lock screen in the terminal"; fi
    fi

    case $KEYBOARD in
    qwerty) LAYOUT=us VARIANT='' ;;
    azerty) LAYOUT=fr VARIANT='' ;;
    *:*) LAYOUT=${KEYBOARD%%:*} VARIANT=${KEYBOARD#*:} ;;
    *) LAYOUT=$KEYBOARD VARIANT='' ;;
    esac
    [[ $LAYOUT$VARIANT =~ ^[A-Za-z0-9_,()-]+$ ]] || die "Not a keyboard layout: $KEYBOARD"
    [[ $TERMINAL =~ ^[A-Za-z0-9_./-]+$ ]] || die "Not a command: $TERMINAL"
    [[ $SHELL_UI = yes || $SHELL_UI = no ]] || die "Unexpected: $SHELL_UI"

    # Ours and never edited: nothing to lose
    if [ -e "$CONF/config.$EXT" ] && [ "$(checksum)" != "$CONFIG_SUM" ]; then
        if [ -z "$CONFIG" ]; then
            CONFIG=keep
            if [ -z "$YES" ]; then ask CONFIG "There already is a configuration in $CONF" keep "keep|your choices above are not applied to it" "new|the current one is kept as a backup"; fi
        fi
    else
        CONFIG=new
    fi
}

checksum() { [ -f "$CONF/config.$EXT" ] && sha256sum < "$CONF/config.$EXT" | cut -d' ' -f1; }

packages() {
    local features=(base "$LANGUAGE")
    if [ "$SHELL_UI" = yes ]; then features+=(shell); fi
    # Any other one is up to the user
    if ! command -v "$TERMINAL" > /dev/null && [[ " ${TERMINALS[*]} " = *" $TERMINAL "* ]]; then features+=("$TERMINAL"); fi
    if [ "$SHELL_UI" = no ]; then features+=("$(panel_terminal)"); fi
    # shellcheck disable=SC2046
    distro_install $(distro_packages "${features[@]}")
}

# frontend uses newm as it has just been built, not one installed before
compile() {
    logged meson setup --prefix "$PREFIX" --libdir lib --buildtype release "$DATA/build/$1" "$2"
    logged ninja -C "$DATA/build/$1"
}

build() {
    : > "$LOG"
    [ -f "$SRC/subprojects/wlroots/meson.build" ] || logged git -C "$SRC" submodule update --init --recursive
    # The previous version stays usable if this fails
    rm -rf "$DATA/build"; mkdir "$DATA/build"
    compile core "$SRC"
    PKG_CONFIG_PATH=$DATA/build/core/meson-uninstalled compile frontend "$FRONTEND"
    rm -rf "$PREFIX"
    logged meson install --no-rebuild --skip-subprojects -C "$DATA/build/core"
    logged meson install --no-rebuild -C "$DATA/build/frontend"
    if [ "$SHELL_UI" = yes ]; then install -Dm644 -t "$PREFIX/share/newm/shell" "$SHELL_SRC"/*.qml; fi
    rm -rf "$DATA/build"
}

commands() {
    mkdir -p "$BIN"
    printf '#!/bin/sh\n# %s\nexec "%s" update "$@"\n' "$MARK" "$FRONTEND/install.sh" > "$PREFIX/bin/$UPDATE"
    chmod +x "$PREFIX/bin/$UPDATE"
    ln -sf "$PREFIX/bin"/* "$BIN"
    # How to share the screen
    mkdir -p "$(dirname "$PORTALS")"
    ln -sf "$PREFIX/share/xdg-desktop-portal/newm-portals.conf" "$PORTALS"
}

session() {
    local file=$DATA/newm.desktop
    printf '# %s\n[Desktop Entry]\nName=newm (%s)\nComment=A touchpad and touchscreen focused wayland compositor\nExec=%s\nType=Application\nDesktopNames=newm\n' \
        "$MARK" "$LANGUAGE" "$PREFIX/bin/start-newm" > "$file"
    [ "$(cat "$file")" = "$(cat "$SESSION" 2> /dev/null)" ] || as_root install -Dm644 "$file" "$SESSION"
}

configure() {
    mkdir -p "$CONF"
    local text part=basic run
    run=$(terminal_run "$TERMINAL")
    if [ "$SHELL_UI" = yes ]; then part=shell; fi
    if [ "$CONFIG" = new ] && [ -e "$CONF/config.$EXT" ] && [ "$(checksum)" != "$CONFIG_SUM" ]; then
        local backup; backup=$CONF/config.$EXT.$(date +%Y%m%d-%H%M%S)
        mv "$CONF/config.$EXT" "$backup"
        echo "Your previous configuration is now $backup"
    fi
    text=$(cat "$FRONTEND/installer/head.$EXT" "$FRONTEND/installer/$part.$EXT")
    text=${text//@DATE@/"$(date +%F)"}
    text=${text//@TERMINAL@/"$TERMINAL"}
    text=${text//@TERMINAL_RUN@/"$run"}
    text=${text//@PANEL_RUN@/"$(terminal_run "$(panel_terminal)")"}
    text=${text//@XKB_LAYOUT@/"$LAYOUT"}
    text=${text//@XKB_VARIANT@/"$VARIANT"}
    text=${text//@SHELL@/"$PREFIX/share/newm/shell"}
    text=${text//@BIN@/"$PREFIX/bin"}
    if [ "$CONFIG" = keep ]; then
        printf '%s\n' "$text" > "$CONF/config.example.$EXT"
        echo "Your configuration has not been touched, one with the options chosen now is $CONF/config.example.$EXT"
    else
        printf '%s\n' "$text" > "$CONF/config.$EXT"
        CONFIG_SUM=$(checksum)
    fi
    if [ -d "$PREFIX/share/newm-$EXT/types" ] && [ ! -e "$CONF/.luarc.json" ]; then
        printf '{ "workspace.library": ["%s"] }\n' "$PREFIX/share/newm-$EXT/types" > "$CONF/.luarc.json"
    fi
    if [ "$SHELL_UI" = yes ] && [ ! -e "$CONF/shell.json" ]; then
        cat > "$CONF/shell.json" <<EOF
{
    "accent": "#5cc8c0",
    "font": "Inter",
    "clock": "HH:mm",
    "terminal": "$run",
    "notificationTimeout": 6000
}
EOF
    elif [ "$SHELL_UI" = yes ]; then
        sed -i "s#\(\"terminal\": *\)\"[^\"]*\"#\1\"$run\"#" "$CONF/shell.json"
    fi
}

save_options() {
    declare -p TERMINAL KEYBOARD SHELL_UI CONFIG_SUM SESSION_ENTRY | sed 's/^declare -[^ ]* //' > "$OPTIONS"
}

cmd_install() {
    local update=$1
    if [ -z "$update" ]; then
        echo "${B}newm${N} - installation for $USER_NAME"
        [ -n "$YES" ] || { : < /dev/tty; } 2> /dev/null || die "No terminal to ask questions on, use --yes and the options in --help"
        choose
        echo
        echo "  terminal  $TERMINAL"
        echo "  keyboard  $KEYBOARD"
        echo "  shell     $SHELL_UI"
        echo "  config    $CONFIG"
        echo
        if [ -z "$YES" ]; then
            local go; ask go "Go ahead?" yes "yes|" "no|"
            [ "$go" = yes ] || exit 0
            echo
        fi
    fi

    mkdir -p "$DATA"
    if [ -z "$SKIP_PACKAGES" ]; then step "System packages"; packages; fi
    step "Building"; build
    commands
    if [ -z "$update" ]; then step "Configuration"; configure; fi
    save_options
    if [ "$SESSION_ENTRY" = yes ]; then step "Login screen"; session; fi

    echo
    if [ -n "$update" ]; then step "Updated, takes effect the next time newm starts"; return; fi
    step "Done"
    echo "Log out and choose ${B}newm ($LANGUAGE)${N} on the login screen, or run ${B}start-newm${N} from a tty."
    case ":$PATH:" in *":$BIN:"*) ;; *) echo "$BIN is not in your PATH, from a tty use $BIN/start-newm" ;; esac
    echo
    echo "  Super                overview             Super+Enter      terminal"
    echo "  Super+Space          launcher             Super+q          close window"
    echo "  Super+arrows/hjkl    change window        Super+f          fullscreen"
    if [ "$SHELL_UI" = yes ]; then
    echo "  Super+a              quick settings       Super+p          lock"
    else
    echo "  Super+p              lock"
    fi
    echo "  Super+Shift+p        quit"
    echo
    echo "All shortcuts and settings: $CONF/config.$EXT"
    echo "Later: $UPDATE, or $FRONTEND/install.sh uninstall"
}

cmd_update() {
    [ -f "$OPTIONS" ] || die "newm has not been installed with this installer"
    if [ -z "$RESTARTED" ]; then
        local dir
        step "Sources"
        for dir in "$SRC" "$FRONTEND" "$SHELL_SRC"; do
            git -C "$dir" rev-parse '@{upstream}' > /dev/null 2>&1 || continue
            git -C "$dir" pull --ff-only --recurse-submodules || warn "Could not update $dir, using it as it is"
        done
        # This script might be a new one now
        RESTARTED=1 exec "$SRC/install.sh" "${ARGS[@]}"
    fi
    cmd_install update
}

cmd_uninstall() {
    local f go=yes
    [ -f "$OPTIONS" ] || die "newm has not been installed with this installer"
    if [ -z "$YES" ]; then
        ask go "Remove newm? Your configuration in $CONF and system packages are kept" no "yes|" "no|"
        [ "$go" = yes ] || exit 0
    fi
    for f in "$BIN"/* "$PORTALS"; do
        case $(readlink "$f") in "$PREFIX"/*) rm "$f" ;; esac
    done
    if grep -qs "$MARK" "$SESSION"; then as_root rm "$SESSION"; fi
    rm -rf "$DATA"
    step "newm has been removed"
}

main() {
    ARGS=("$@")
    local action=install given_terminal='' given_keyboard='' given_shell='' given_session=''
    YES='' CONFIG='' CONFIG_SUM='' SKIP_PACKAGES='' RESTARTED=${RESTARTED:-}
    USER_NAME=$(id -un)
    value() { [ $# -ge 2 ] && [ -n "$2" ] || die "$1 needs a value"; }
    while [ $# -gt 0 ]; do
        case $1 in
        install | update | uninstall)
            action=$1 ;;
        --terminal) value "$@"; given_terminal=$2; shift ;;
        --keyboard) value "$@"; given_keyboard=$2; shift ;;
        --shell) given_shell=yes ;;
        --no-shell) given_shell=no ;;
        --config) value "$@"; CONFIG=$2; shift; [[ $CONFIG = keep || $CONFIG = new ]] || die "--config: keep or new" ;;
        --frontend) shift ;;
        --skip-packages) SKIP_PACKAGES=1 ;;
        --no-session) given_session=no ;;
        -y | --yes) YES=1 ;;
        -h | --help) usage; exit ;;
        *) usage >&2; die "Unknown option: $1" ;;
        esac
        shift
    done

    [ "$(id -u)" != 0 ] || die "Please run this as your user, it asks for more rights when needed"
    [[ $DATA$CONF$BIN != *[[:space:]\"\\]* ]] || die "newm does not support paths with spaces: $DATA"

    TERMINAL='' KEYBOARD='' SHELL_UI='' SESSION_ENTRY=yes
    if [ -f "$OPTIONS" ]; then
        # shellcheck source=/dev/null
        . "$OPTIONS"
        # Installing again: ask again
        if [ "$action" = install ]; then TERMINAL='' KEYBOARD='' SHELL_UI=''; fi
    fi
    TERMINAL=${given_terminal:-$TERMINAL} KEYBOARD=${given_keyboard:-$KEYBOARD} SHELL_UI=${given_shell:-$SHELL_UI}
    SESSION_ENTRY=${given_session:-$SESSION_ENTRY}

    if [ "$action" = uninstall ]; then cmd_uninstall; return; fi
    [ "$SHELL_UI" != yes ] || [ -f "$SHELL_SRC/shell.qml" ] || die "The desktop shell is a repository of its own: newm-next-shell is expected next to newm-next-core, or in \$NEWM_SHELL. Otherwise use install --no-shell"
    [ "$action" = install ] || [ -z "$given_terminal$given_keyboard$given_shell$CONFIG" ] || die "To change options, run install again instead of update"
    [ -n "$SKIP_PACKAGES" ] || load_distro
    "cmd_$action" "$([ "$action" = update ] && echo update || true)"
}

SRC=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
[ "${1:-}" = --frontend ] && [ -d "${2:-}/installer" ] || die "Please run install.sh of newm-next-py or newm-next-lua instead"
FRONTEND=$(realpath "$2")
SHELL_SRC=${NEWM_SHELL:-$SRC/../newm-next-shell}
if [ -f "$FRONTEND/installer/head.py" ]; then LANGUAGE=python EXT=py UPDATE=newm-py-update; else LANGUAGE=lua EXT=lua UPDATE=newm-lua-update; fi
DATA=${XDG_DATA_HOME:-$HOME/.local/share}/newm-$LANGUAGE
PREFIX=$DATA/prefix
PORTALS=${XDG_DATA_HOME:-$HOME/.local/share}/xdg-desktop-portal/newm-portals.conf
SESSION=/usr/share/wayland-sessions/newm-$LANGUAGE-user.desktop
OPTIONS=$DATA/options
LOG=$DATA/install.log
main "$@"
exit

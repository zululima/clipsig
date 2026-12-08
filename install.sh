#!/usr/bin/env bash
# Builds clipsig and installs it for this user: ~/.local/bin, the Plasma menu and the icon.
set -euo pipefail
cd "$(dirname "$0")"
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
install -Dm755 build/clipsig "$HOME/.local/bin/clipsig"
install -Dm644 clipsig.svg "$HOME/.local/share/icons/hicolor/scalable/apps/clipsig.svg"
mkdir -p "$HOME/.local/share/applications"
sed "s|@BIN@|$HOME/.local/bin/clipsig|" clipsig.desktop.in > "$HOME/.local/share/applications/clipsig.desktop"
kbuildsycoca6 >/dev/null 2>&1 || true

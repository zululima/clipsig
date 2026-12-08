#!/usr/bin/env bash
# Draws the README banner at twice its size and the 1280x640 social preview from their SVGs.
set -euo pipefail
cd "$(dirname "$0")"
rsvg-convert -w 2560 -h 800 banner.svg -o banner.png
rsvg-convert -w 1280 -h 640 social-preview.svg -o social-preview.png

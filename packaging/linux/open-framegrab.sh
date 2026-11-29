#!/bin/sh
# What the Steam library shortcut runs. Steam starts games with its own libraries first in the path; FrameGrab uses
# SteamOS's (SDL2, Vulkan, cairo), so put the system's back before starting it.
unset LD_PRELOAD
[ -n "${SYSTEM_LD_LIBRARY_PATH+x}" ] && export LD_LIBRARY_PATH="$SYSTEM_LD_LIBRARY_PATH"
exec "$(dirname "$(readlink -f "$0")")/framegrab" "$@"

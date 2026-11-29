#!/bin/sh
# What the dashboard's + menu runs. Starts FrameGrab detached from Steam, so Steam doesn't treat it as a running game,
# or opens its controls if it's already running.
unset LD_PRELOAD
[ -n "${SYSTEM_LD_LIBRARY_PATH+x}" ] && export LD_LIBRARY_PATH="$SYSTEM_LD_LIBRARY_PATH"
setsid -f "$(dirname "$(readlink -f "$0")")/framegrab" --open >/dev/null 2>&1 </dev/null
exit 0

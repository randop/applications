#!/bin/sh

# Prepare monitor configuration
echo "Preparing display..."
xrandr --auto
sleep 1

# Disable the X screensaver blanking
xset s off
xset s noblank

# Disable DPMS (monitor power off/standby/suspend)
xset -dpms

# opsd serves status over an abstract Unix socket (@opsd)
exec /usr/local/bin/devsecops

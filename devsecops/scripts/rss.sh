#!/bin/sh

# This prints the resident set size (RSS)
# the physical RAM currently mapped into the process.
ps -o rss= $(pidof opsd) | awk '{printf "%.1f MiB\n", $1/1024}'

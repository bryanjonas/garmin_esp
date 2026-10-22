#!/bin/bash
# show printable, non-IDF-log lines of the ESP log; usage: lg.sh LOG [tail_n]
strings -n 3 "$1" | grep -avE '^[IWD] \(|^FB64' | cut -c1-200 | tail -n ${2:-40}

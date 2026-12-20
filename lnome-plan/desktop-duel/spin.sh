#!/bin/bash
# like a terminal program with a spinner: one changed line, 10 times a second
i=0; while :; do printf '\r working %d   ' $((i++)); sleep 0.1; done

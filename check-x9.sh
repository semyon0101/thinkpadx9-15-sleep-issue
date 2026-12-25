#!/bin/bash
set -eu
cd -- "$(dirname -- "$0")"
umask 077
file=$(mktemp "resume-$(date +%Y%m%d-%H%M%S)-XXXXXX.csv")
printf 'Файл замера — %s/%s\n' "$PWD" "$file"
started=$(date +%s)
# Observation only. The kernel module or the legacy hook handles PL1.
{ sudo /usr/bin/python3 -I ./x9_resume.py; } > "$file"
log=${file%.csv}.log
journalctl -b --since "@$started" --no-pager -o short-iso-precise \
    -g 'PM: suspend (entry|exit)|lnl_pl1_resume_fix|X9 PL1|x9-pl1\.service|Finished System Suspend' > "$log"
printf 'Журнал пробуждения — %s/%s\n' "$PWD" "$log"

#!/bin/bash
SUP="/Library/Application Support/EM7430Cellular"
HP=$(ps -eo pid,comm | awk '$2=="/Library/PrivilegedHelperTools/local.em7430.CellularHelper" {print $1; exit}')
echo "Helper PID=$HP"
echo "=== PIPE fd count (was 2555 BEFORE fix) ==="
lsof -p "$HP" 2>/dev/null | grep -c PIPE
echo "=== total fd ==="
lsof -p "$HP" 2>/dev/null | wc -l
echo "=== threads ==="
ps -M "$HP" 2>/dev/null | wc -l
echo "=== stuck em74xx/mbim children ==="
ps -eo pid,ppid,stat,etime,comm | grep -E 'em74xx|mbim_lte' | grep -v grep
echo "(nothing above = clean)"
echo "=== runCapture timeouts AFTER fixed-helper start (18:14:41Z) ==="
awk '/2026-12-08T18:14:41Z Helper/{f=1} f && /runCapture timeout/{c++} END{print c+0}' "$SUP/helper.log"
echo "=== engine start errors AFTER fix ==="
awk '/2026-12-08T18:14:41Z Helper/{f=1} f && /LTE start error/{c++} END{print c+0}' "$SUP/helper.log"

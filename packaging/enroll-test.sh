#!/usr/bin/env bash
# Check that enrollment rejects a different finger, on a throwaway enrollment.
#
# usage: enroll-test.sh [FINGER] [OTHER] [LOG]
#
#   FINGER  finger to enroll for the test (default: left-little-finger). It must
#           not be enrolled already; the test print is deleted at the end.
#   OTHER   finger to use for the "wrong finger" touches (default: right thumb);
#           only used for the prompt.
#   LOG     results file (default: ./enroll-test.csv), one row per capture:
#           capture,finger,score,verdict
#
# Enroll FINGER as usual. Once 6 stages are accepted, the script asks for 2
# touches with OTHER: the driver should reject both as a different finger.
# Each capture's score (best match against the templates enrolled so far) and
# verdict are shown live, read from fprintd's journal with score logging turned
# on by a temporary systemd drop-in under /run, removed on exit.
set -euo pipefail

finger=${1:-left-little-finger}
other=${2:-right thumb}
out=${3:-enroll-test.csv}

# Must match egis0576.h
CHECK_FROM=3       # EGIS0576_ENROLL_CHECK_FROM
MIN_SCORE=0.5      # EGIS0576_ENROLL_MIN_SCORE
SWITCH_AT=6        # accepted stages before the wrong-finger touches
WRONG_TOUCHES=2

case "${1:-}" in -h|--help) sed -n '2,18p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;; esac

if fprintd-list "$USER" 2>/dev/null | grep -qE -- "- #[0-9]+: $finger\$"; then
  echo "$finger is already enrolled; pick a finger that isn't, so the test can delete it." >&2
  exit 1
fi

dropin=/run/systemd/system/fprintd.service.d/egis0576-score-test.conf
enroll_log=$(mktemp --tmpdir egis0576-enroll.XXXXXX.log)
journal_pid=
enroll_pid=

echo "==> Authenticating sudo now, while fprintd still runs normally"
sudo -v

cleanup() {
  [ -n "$enroll_pid" ] && kill "$enroll_pid" 2>/dev/null || true
  [ -n "$journal_pid" ] && kill "$journal_pid" 2>/dev/null || true
  exec 3<&- 2>/dev/null || true
  if fprintd-list "$USER" 2>/dev/null | grep -qE -- "- #[0-9]+: $finger\$"; then
    echo "==> Deleting the test print ($finger)"
    fprintd-delete "$USER" -f "$finger" >/dev/null || echo "    Delete failed. Run: fprintd-delete $USER -f $finger" >&2
  fi
  rm -f "$enroll_log"
  echo "==> Removing the score-logging drop-in and restarting fprintd"
  if sudo rm -f "$dropin" && sudo systemctl daemon-reload && sudo systemctl restart fprintd.service; then
    echo "    fprintd is back to normal."
  else
    echo "    Cleanup failed. Run: sudo rm -f $dropin && sudo systemctl daemon-reload && sudo systemctl restart fprintd" >&2
  fi
}
trap cleanup EXIT

echo "==> Restarting fprintd with score logging"
sudo mkdir -p "${dropin%/*}"
printf '[Service]\nEnvironment=G_MESSAGES_DEBUG=libfprint-egis0576\n' | sudo tee "$dropin" >/dev/null
sudo systemctl daemon-reload
sudo systemctl restart fprintd.service

exec 3< <(journalctl -f -n 0 -q -u fprintd.service -o cat)
journal_pid=$!
sleep 1

echo "capture,finger,score,verdict" >"$out"
echo "==> Enrolling $finger. Touch with your $finger; lift fully between touches."
fprintd-enroll -f "$finger" "$USER" >"$enroll_log" 2>&1 &
enroll_pid=$!

cap=0 stage=0 pending= wrong_left=-1 using=$finger

report() { # verdict score
  printf '  capture %2d  %-22s score %-6s  %s\n' "$cap" "$using" "$2" "$1"
  echo "$cap,$using,$2,$1" >>"$out"
  if [ "$wrong_left" -gt 0 ]; then
    wrong_left=$((wrong_left - 1))
    if [ "$wrong_left" -eq 0 ]; then
      using=$finger
      echo ">>> Back to your $finger until enrollment finishes."
    fi
  fi
}

reject() {
  if [ "$stage" -ge "$CHECK_FROM" ] && awk -v s="$1" -v m="$MIN_SCORE" 'BEGIN { exit !(s < m) }'; then
    report "rejected: different finger" "$1"
  else
    report "rejected: area already enrolled" "$1"
  fi
}

# Read until fprintd-enroll has exited and the journal has gone quiet, so the
# last captures are not lost.
while :; do
  if IFS= read -r -t 0.7 -u 3 line; then
    case "$line" in
      *"Enroll capture: best score vs existing templates "*)
        [ -n "$pending" ] && reject "$pending"
        cap=$((cap + 1))
        pending=${line##* }
        ;;
      *"Enroll stage "*)
        if [ -z "$pending" ]; then cap=$((cap + 1)); pending=-; fi
        s=${line##*Enroll stage }
        stage=${s%%/*}
        report "accepted (stage $stage)" "$pending"
        pending=
        if [ "$stage" -eq "$SWITCH_AT" ] && [ "$wrong_left" -lt 0 ]; then
          wrong_left=$WRONG_TOUCHES
          using=$other
          echo ">>> Now touch with your $other, $WRONG_TOUCHES times. Both should be rejected."
        fi
        ;;
    esac
  elif [ -n "$pending" ]; then
    reject "$pending"
    pending=
  elif ! kill -0 "$enroll_pid" 2>/dev/null; then
    break
  fi
done
wait "$enroll_pid" || true
enroll_pid=
grep -q 'enroll-completed' "$enroll_log" && echo "==> Enrollment completed." ||
  echo "==> Enrollment did not complete: $(grep -o 'enroll-[a-z-]*' "$enroll_log" | tail -1)"

echo
awk -F, -v f="$finger" 'NR > 1 {
    if ($2 == f) { n++; if ($4 ~ /different finger/) fr++; if ($4 ~ /already enrolled/) dup++ }
    else { w++; if ($4 ~ /different finger/) wr++; else wa = wa " " $1 "(" $4 ")" }
  }
  END {
    printf "wrong finger: %d of %d touches rejected as a different finger%s\n", wr, w, (wa ? "; not:" wa : "")
    printf "%s: %d captures, %d rejected as a different finger, %d as already enrolled\n", f, n, fr, dup
  }' "$out"
echo "Details: $out"

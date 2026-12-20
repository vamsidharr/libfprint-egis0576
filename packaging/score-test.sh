#!/usr/bin/env bash
# Measure egis0576 match scores, to check the match threshold against real data.
#
# usage: score-test.sh genuine|impostor N [CSV]
#        score-test.sh summary [CSV]
#
#   genuine   touch the sensor with fingers you HAVE enrolled
#   impostor  touch it with fingers you have NOT enrolled (other people's
#             fingers are the best test)
#   N         number of touches in this round
#   CSV       results file, appended to (default: ./scores.csv)
#
# Each touch runs `fprintd-verify -f any`, which identifies against all of your
# enrolled fingers, and records the driver's score against each one, read from
# fprintd's journal. For the duration of a round, a temporary systemd drop-in
# (under /run, so a reboot also clears it) turns on that logging; it is removed
# on exit.
#
# Rows: label,touch,finger,score, where touch is <round start time>-<n> so
# rounds appended to one file stay apart. A touch is accepted when its best score
# reaches the threshold (THRESHOLD, default 0.72, the driver's value).
set -euo pipefail

THRESHOLD=${THRESHOLD:-0.72}

summary() {
  local csv=$1
  [ -s "$csv" ] || { echo "No results in $csv yet."; return; }
  awk -F, -v t="$THRESHOLD" '
    { k = $1 "," $2; if (!(k in best) || $4 > best[k]) best[k] = $4; label[k] = $1 }
    END {
      for (k in best) {
        l = label[k]; n[l]++
        if (best[k] >= t) acc[l]++
        if (!(l in hi) || best[k] > hi[l]) hi[l] = best[k]
        if (!(l in lo) || best[k] < lo[l]) lo[l] = best[k]
      }
      printf "threshold %.2f\n", t
      if (n["genuine"]) {
        printf "genuine:  %d touches, %d accepted (%.0f%%), best score per touch %.3f to %.3f\n",
          n["genuine"], acc["genuine"], 100 * acc["genuine"] / n["genuine"], lo["genuine"], hi["genuine"]
      }
      if (n["impostor"]) {
        m = n["impostor"]; a = acc["impostor"] + 0
        printf "impostor: %d touches, %d accepted, highest score %.3f\n", m, a, hi["impostor"]
        # one-sided 95% upper bound on the per-touch false accept rate
        if (a == 0) ub = 1 - exp(log(0.05) / m)
        else { p = a / m; ub = p + 1.645 * sqrt(p * (1 - p) / m) }
        printf "          false accepts per touch: at most %.1f%% (95%% confidence)\n", 100 * ub
        printf "          with pam_fprintd'\''s 3 tries: at most %.1f%% per login\n", 100 * (1 - (1 - ub) ^ 3)
      }
    }' "$csv"
}

mode=${1:-}
case "$mode" in
  summary) summary "${2:-scores.csv}"; exit 0 ;;
  genuine|impostor) ;;
  *) sed -n '2,21p' "$0" | sed 's/^# \{0,1\}//'; exit 1 ;;
esac
n=${2:?number of touches}
csv=${3:-scores.csv}
dropin=/run/systemd/system/fprintd.service.d/egis0576-score-test.conf
cursor=$(mktemp --tmpdir egis0576-scores.XXXXXX.cursor)

echo "==> Authenticating sudo now, while fprintd still runs normally"
sudo -v

cleanup() {
  rm -f "$cursor"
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
printf '[Service]\nEnvironment=G_MESSAGES_DEBUG=libfprint-egis0576 EGIS0576_FULL_SCORES=1\n' |
  sudo tee "$dropin" >/dev/null
sudo systemctl daemon-reload
sudo systemctl restart fprintd.service
# Start reading the journal from here on.
journalctl -u fprintd.service -n 1 -q --cursor-file="$cursor" >/dev/null

round=$(date +%s)
echo "==> $n touches labelled '$mode'. Lift fully between touches."
for i in $(seq 1 "$n"); do
  echo "--- touch $i of $n"
  result=$(timeout 30 fprintd-verify -f any "$USER" 2>&1 | grep -o 'verify-[a-z-]*' | tail -1 || true)
  sleep 0.5
  scores=$(journalctl -u fprintd.service -o cat -q --cursor-file="$cursor" |
    sed -nE 's/.*Identify score vs print [0-9]+ \(([^)]*)\): ([-0-9.]+).*/\1 \2/p')
  if [ -z "$scores" ]; then
    echo "    ${result:-timeout}, no scores logged (touch not captured?)"
    continue
  fi
  while read -r finger score; do
    echo "$mode,$round-$i,$finger,$score" >>"$csv"
  done <<<"$scores"
  echo "    ${result:-?}: $(tr '\n' ' ' <<<"$scores")"
  sleep 1
done

echo
summary "$csv"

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
# enrolled fingers, and records the driver's score against each one. For the
# duration of a round, fprintd is replaced by a copy that logs those scores;
# the normal service comes back on exit.
#
# Rows: label,touch,finger,score. A touch is accepted when its best score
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
  *) sed -n '2,19p' "$0" | sed 's/^# \{0,1\}//'; exit 1 ;;
esac
n=${2:?number of touches}
csv=${3:-scores.csv}
log=$(mktemp --tmpdir egis0576-scores.XXXXXX.log)

echo "==> Authenticating sudo now, while the normal fprintd still runs"
sudo -v

fprintd_pid=
cleanup() {
  [ -n "$fprintd_pid" ] && sudo kill "$fprintd_pid" 2>/dev/null || true
  wait 2>/dev/null || true
  rm -f "$log"
  echo "==> Debug fprintd stopped; the normal service starts again on next use."
}
trap cleanup EXIT

echo "==> Starting fprintd with score logging"
sudo systemctl stop fprintd.service
sudo env G_MESSAGES_DEBUG=libfprint-egis0576 EGIS0576_FULL_SCORES=1 /usr/lib/fprintd --no-timeout </dev/null >"$log" 2>&1 &
fprintd_pid=$!
for _ in $(seq 50); do
  busctl --system status net.reactivated.Fprint >/dev/null 2>&1 && break
  sleep 0.2
done

echo "==> $n touches labelled '$mode'. Lift fully between touches."
for i in $(seq 1 "$n"); do
  echo "--- touch $i of $n"
  start=$(wc -l <"$log")
  result=$(timeout 30 fprintd-verify -f any "$USER" 2>&1 | grep -o 'verify-[a-z-]*' | tail -1 || true)
  sleep 0.3
  scores=$(tail -n +"$((start + 1))" "$log" |
    sed -nE 's/.*Identify score vs print [0-9]+ \(([^)]*)\): ([-0-9.]+).*/\1 \2/p')
  if [ -z "$scores" ]; then
    echo "    ${result:-timeout}, no scores logged (touch not captured?)"
    continue
  fi
  while read -r finger score; do
    echo "$mode,$i,$finger,$score" >>"$csv"
  done <<<"$scores"
  echo "    ${result:-?}: $(tr '\n' ' ' <<<"$scores")"
  sleep 1
done

echo
summary "$csv"

#!/usr/bin/env bash
# mod-notify: check both moderation queues, send one notification when something new is pending
set -euo pipefail

env_file="${MOD_ENV:-$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")/../mod.env}"
if [ -f "$env_file" ]; then set -a; . "$env_file"; set +a; fi

base="${LOREKEEPER_URL:-http://127.0.0.1:3050}"
auth=()
if [ -n "${MOD_AUTH:-}" ]; then auth=(-u "$MOD_AUTH"); fi

state_dir="${XDG_STATE_HOME:-$HOME/.local/state}/mod-notify"
state_file="$state_dir/pending_ids"
mkdir -p "$state_dir"

fetch() { curl -fsS --max-time 10 "${auth[@]}" "$1"; }

notify() {
  local subject="$1" body="$2"
  if command -v notify-send >/dev/null 2>&1; then
    notify-send "$subject" "$body" || true
  fi
  if [ -n "${SMTP_URL:-}" ]; then
    : "${MAIL_FROM:?set MAIL_FROM}" "${MAIL_TO:?set MAIL_TO}"
    printf 'From: %s\nTo: %s\nDate: %s\nSubject: %s\nContent-Type: text/plain; charset=utf-8\n\n%s\n' \
      "$MAIL_FROM" "$MAIL_TO" "$(date -R)" "$subject" "$body" |
      curl -fsS --max-time 20 --ssl-reqd "$SMTP_URL" \
        --user "${SMTP_USER:-}:${SMTP_PASS:-}" \
        --mail-from "$MAIL_FROM" --mail-rcpt "$MAIL_TO" -T -
  fi
  echo "$subject: $body"
}

msgs_json=$(fetch "$base/api/messages/pending")
wm_json=$(fetch "$base/api/webmentions/pending")

guestbook=$(jq '[.[] | select(.page == "guestbook")] | length' <<<"$msgs_json")
comments=$(jq '[.[] | select(.page != "guestbook")] | length' <<<"$msgs_json")
webmentions=$(jq 'length' <<<"$wm_json")

current=$({ jq -r '.[] | "m\(.id)"' <<<"$msgs_json"; jq -r '.[] | "w\(.id)"' <<<"$wm_json"; } | sort)
previous=$(cat "$state_file" 2>/dev/null || true)
new_count=$(comm -13 <(printf '%s\n' "$previous") <(printf '%s\n' "$current") | grep -c . || true)

# nothing new since the last run (items you handled simply drop out of the saved list)
if [ "$new_count" -eq 0 ]; then
  printf '%s\n' "$current" > "$state_file"
  exit 0
fi

summary=""
add() { if [ "$2" -gt 0 ]; then summary+="${summary:+, }$2 $1"; fi; return 0; }
add "guestbook" "$guestbook"
add "comments" "$comments"
add "webmentions" "$webmentions"

notify "cheztervargas.com: pending moderation" "$summary. Run: modqueue"

# saved only after a successful notify, so a failed send is retried next hour
printf '%s\n' "$current" > "$state_file"

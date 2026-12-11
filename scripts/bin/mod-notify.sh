#!/usr/bin/env bash
# mod-notify: check what is held for review and what was published, send one notification when something is new
set -euo pipefail

env_file="${MOD_ENV:-$HOME/.mod.env}"
if [ -f "$env_file" ]; then set -a; . "$env_file"; set +a; fi

base="${LOREKEEPER_URL:-http://127.0.0.1:3050}"
auth=()
if [ -n "${MOD_AUTH:-}" ]; then auth=(-u "$MOD_AUTH"); fi

state_dir="${XDG_STATE_HOME:-$HOME/.local/state}/mod-notify"
state_file="$state_dir/pending_ids"
published_msg_file="$state_dir/published_msg_max"
published_wm_file="$state_dir/published_wm_max"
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
published_msgs_json=$(fetch "$base/api/messages/recent?limit=100")
published_wm_json=$(fetch "$base/api/webmentions")

guestbook=$(jq '[.[] | select(.page == "guestbook")] | length' <<<"$msgs_json")
comments=$(jq '[.[] | select(.page != "guestbook")] | length' <<<"$msgs_json")
webmentions=$(jq 'length' <<<"$wm_json")

current=$({ jq -r '.[] | "m\(.id)"' <<<"$msgs_json"; jq -r '.[] | "w\(.id)"' <<<"$wm_json"; } | sort)
previous=$(cat "$state_file" 2>/dev/null || true)
new_count=$(comm -13 <(printf '%s\n' "$previous") <(printf '%s\n' "$current") | grep -c . || true)

# ids only ever grow, so the highest one seen is enough to tell what is new. Pending ids count too,
# otherwise approving a held item by hand would look like something new was published.
# A missing file is the first run: it records where things stand and announces nothing
max_id() { printf '%s\n%s\n' "$1" "$2" | jq -s '[.[][].id] | max // 0'; }
max_msg_id=$(max_id "$published_msgs_json" "$msgs_json")
max_wm_id=$(max_id "$published_wm_json" "$wm_json")
last_msg_id=$(cat "$published_msg_file" 2>/dev/null || echo "$max_msg_id")
last_wm_id=$(cat "$published_wm_file" 2>/dev/null || echo "$max_wm_id")

new_guestbook=$(jq --argjson last "$last_msg_id" '[.[] | select(.id > $last and .page == "guestbook")] | length' <<<"$published_msgs_json")
new_comments=$(jq --argjson last "$last_msg_id" '[.[] | select(.id > $last and .page != "guestbook")] | length' <<<"$published_msgs_json")
new_wm_count=$(jq --argjson last "$last_wm_id" '[.[] | select(.id > $last)] | length' <<<"$published_wm_json")
new_wm_types=$(jq -r --argjson last "$last_wm_id" '[.[] | select(.id > $last)] | group_by(.type) | map("\(length) \(.[0].type)") | join(", ")' <<<"$published_wm_json")
new_published=$((new_guestbook + new_comments + new_wm_count))

save_state() {
  printf '%s\n' "$current" > "$state_file"
  printf '%s\n' "$max_msg_id" > "$published_msg_file"
  printf '%s\n' "$max_wm_id" > "$published_wm_file"
}

# nothing new since the last run (items you handled simply drop out of the saved list)
if [ "$new_count" -eq 0 ] && [ "$new_published" -eq 0 ]; then
  save_state
  exit 0
fi

held=""
add_held() { if [ "$2" -gt 0 ]; then held+="${held:+, }$1 $2"; fi; return 0; }
add_held "guestbook" "$guestbook"
add_held "comments" "$comments"
add_held "webmentions" "$webmentions"

published=""
add_published() { if [ "$2" -gt 0 ]; then published+="${published:+, }$1 $2"; fi; return 0; }
add_published "guestbook" "$new_guestbook"
add_published "comments" "$new_comments"
if [ "$new_wm_count" -gt 0 ]; then
  published+="${published:+, }webmentions $new_wm_count ($new_wm_types)"
fi

subject="cheztervargas.com: new activity"
body=""
if [ "$new_count" -gt 0 ]; then
  subject="cheztervargas.com: pending moderation"
  body+="Pending review: $held"$'\n'
fi
if [ -n "$published" ]; then
  body+="Published: $published"$'\n'
fi
body+="Run: modqueue (pending) or modqueue recent msg (to reply)"

notify "$subject" "$body"

# saved only after a successful notify, so a failed send is retried next hour
save_state


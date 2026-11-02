#!/usr/bin/env bash
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

mkdir -p ~/.local/bin
ln -sf "$here/bin/modqueue" ~/.local/bin/modqueue
ln -sf "$here/bin/mod-notify.sh" ~/.local/bin/mod-notify.sh

if [ ! -f "$here/mod.env" ]; then
  install -m 600 /dev/null "$here/mod.env"
  cat > "$here/mod.env" <<'EOF'
LOREKEEPER_URL='https://cheztervargas.com'
MOD_AUTH='user:password'

SMTP_URL='smtp://smtp.mail.me.com:587'
SMTP_USER=''
SMTP_PASS=''
MAIL_FROM=''
MAIL_TO=''
EOF
  echo "created $here/mod.env, fill it in before the first run"
fi

for unit in mod-notify.service mod-notify.timer; do
  if [ -L ~/.config/systemd/user/"$unit" ]; then rm ~/.config/systemd/user/"$unit"; fi
done

systemctl --user link "$here/systemd/mod-notify.service" "$here/systemd/mod-notify.timer"
systemctl --user daemon-reload
systemctl --user enable --now mod-notify.timer

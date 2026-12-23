#!/usr/bin/env bash
# Build and install libfprint with the EgisTec EH576 (1c7a:0576) driver, then enroll a finger.
set -euo pipefail
cd "$(dirname "$0")"

pkg=libfprint-egis0576-$(source PKGBUILD && echo "$pkgver-$pkgrel")-x86_64.pkg.tar.zst
if [ ! -f "$pkg" ]; then
  echo "==> Building $pkg"
  makepkg -s
fi

echo "==> Installing $pkg (pacman will ask to replace the stock libfprint: answer y)"
sudo pacman -U "$pkg"

echo "==> Restarting fprintd"
sudo systemctl stop fprintd.service || true
sudo udevadm control --reload
sudo udevadm trigger --subsystem-match=usb

echo "==> Detected readers:"
fprintd-list "$USER"

relogin=""
# Before enrolling, so the lock screen is never left with fingerprint on and no fix.
if gnome-shell --version 2>/dev/null | grep -q '^GNOME Shell 51\.'; then
  ext=fprint-unlock-fix@local
  echo
  echo "==> GNOME Shell 51: installing $ext (fixes the first-unlock fingerprint loop;"
  echo "    see gnome51-unlock-fix/README.md)"
  dest="$HOME/.local/share/gnome-shell/extensions/$ext"
  mkdir -p "$dest"
  cp gnome51-unlock-fix/metadata.json gnome51-unlock-fix/extension.js "$dest/"
  enabled=$(gsettings get org.gnome.shell enabled-extensions)
  if [[ $enabled != *"'$ext'"* ]]; then
    if [[ $enabled == "@as []" || $enabled == "[]" ]]; then
      gsettings set org.gnome.shell enabled-extensions "['$ext']"
    else
      gsettings set org.gnome.shell enabled-extensions "${enabled%]}, '$ext']"
    fi
  fi
  # Guard: lock-screen fingerprint goes off whenever the extension isn't loaded.
  install -Dm755 gnome51-unlock-fix/fprint-unlock-guard "$HOME/.local/bin/fprint-unlock-guard"
  install -Dm644 gnome51-unlock-fix/fprint-unlock-guard.service \
    "$HOME/.config/systemd/user/fprint-unlock-guard.service"
  systemctl --user daemon-reload
  systemctl --user enable fprint-unlock-guard.service
  systemctl --user restart fprint-unlock-guard.service
  relogin=1
fi

echo
echo "==> Enrolling right index finger."
echo "    This driver needs 25 distinct areas (~50 touches; repeats are rejected)."
echo "    Lift fully and move to a new part of the fingertip each time."
fprintd-enroll -f right-index-finger "$USER"

echo
echo "==> Verify: touch the sensor"
fprintd-verify "$USER"

echo
if [ -n "$relogin" ]; then
  echo "Done. Log out and back in (to load the extension), then lock the screen (Super+L)"
  echo "to try fingerprint unlock."
else
  echo "Done. Lock the screen (Super+L) or log out to try fingerprint unlock/login."
fi

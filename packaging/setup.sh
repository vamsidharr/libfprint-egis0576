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

echo
echo "==> Enrolling right index finger."
echo "    This driver needs 25 distinct areas (~50 touches; repeats are rejected)."
echo "    Lift fully and move to a new part of the fingertip each time."
fprintd-enroll -f right-index-finger "$USER"

echo
echo "==> Verify: touch the sensor"
fprintd-verify "$USER"

echo
echo "Done. Lock the screen (Super+L) or log out to try fingerprint unlock/login."

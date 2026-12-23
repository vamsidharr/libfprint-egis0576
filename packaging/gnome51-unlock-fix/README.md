# GNOME Shell 51: first-unlock fingerprint loop

With fingerprint authentication enabled, the **first lock-screen unlock after
each login** on GNOME Shell 51 can go into a loop before a finger ever touches
the sensor. Within a few seconds:

- the session is **logged out**, and
- the lock screen reports **3 failed attempts** and locks the account for
  10 minutes (pam_faillock).

This is not a driver bug: fprintd and pam_fprintd work normally. Later
unlocks in the same session are not affected.

## Cause

1. The lock screen's fingerprint manager starts with reader type `NONE`.
   When the unlock prompt appears it queries fprintd and learns `PRESS`.
2. That change triggers a soft reset of the unlock prompt while the first
   verification is still starting.
3. The reset does not stop the `gdm-fingerprint` conversation GDM already
   runs, so GDM rejects the restart (`conversation gdm-fingerprint started
   more than once`). The prompt treats that as a failure and resets again.
   On the lock screen retries are unlimited, so this repeats about 30 times a
   second.
4. Each round leaves a `gdm-password` worker behind. After about 200, GDM's
   session worker fails with `Too many open files` and crashes, which ends the
   session. The aborted password conversations then count as failed logins,
   which trips faillock.

Signs in `journalctl -b`: hundreds of `PAM adding faulty module` or
`pam_unix(gdm-password:auth): conversation failed` lines within one or two
seconds, then `Too many open files` and `temporarily locked out due to 3
consecutive failed login attempts`.

## Fix

`fprint-unlock-fix@local` is a small GNOME Shell extension that:

1. initializes the fingerprint manager at login, so the first unlock sees no
   reader type change and does not reset, and
2. as a safety net, slows unlock-prompt restarts to one every 2 seconds if
   more than 4 happen within 2 seconds, so a loop can't exhaust GDM.

`setup.sh` installs it automatically on GNOME Shell 51. To install by hand:

```sh
dest=~/.local/share/gnome-shell/extensions/fprint-unlock-fix@local
mkdir -p "$dest" && cp metadata.json extension.js "$dest/"
```

Then log out and back in (GNOME finds new extensions at login), and run:

```sh
gnome-extensions enable fprint-unlock-fix@local
```

## Guard: password-only unlock when the fix isn't loaded

GNOME turns **all** extensions off, without telling you, when the shell
crashes soon after login (`org.gnome.Shell-disable-extensions.service` sets
`org.gnome.shell disable-user-extensions true`). The fix is then gone and the
next unlock loops again.

`fprint-unlock-guard` (a user systemd service, installed by `setup.sh`)
watches for that. Whenever the extension is not active it sets
`org.gnome.login-screen enable-fingerprint-authentication` to `false` for
your user, so the lock screen asks for the password instead of looping, and
shows a notification. When the extension is active again it turns
fingerprint back on, but only if the guard was what turned it off. It does
not touch sudo, the login screen or PAM.

The guard records that it turned fingerprint off in
`~/.local/state/fprint-unlock-guard/disabled-by-guard`. To keep fingerprint
off after the guard disabled it, delete that file. If you turn fingerprint
back on by hand while the fix is still not loaded, the guard turns it off
again.

After an upgrade past GNOME Shell 51 the extension no longer loads, so the
guard keeps lock-screen fingerprint off and says so in its notification. It
cannot tell whether the new version still has the bug. Once you have checked
(see the note at the end), either add the version to `shell-version` or
remove the guard.

To get fingerprint unlock back after such a crash:

```sh
gsettings set org.gnome.shell disable-user-extensions false
```

To install the guard by hand:

```sh
install -Dm755 fprint-unlock-guard ~/.local/bin/fprint-unlock-guard
install -Dm644 fprint-unlock-guard.service ~/.config/systemd/user/fprint-unlock-guard.service
systemctl --user daemon-reload
systemctl --user enable --now fprint-unlock-guard.service
```

To remove the guard:

```sh
systemctl --user disable --now fprint-unlock-guard.service
rm ~/.local/bin/fprint-unlock-guard ~/.config/systemd/user/fprint-unlock-guard.service
systemctl --user daemon-reload
# only if the guard had turned fingerprint off (the marker file exists):
gsettings set org.gnome.login-screen enable-fingerprint-authentication true
rm -rf ~/.local/state/fprint-unlock-guard
```

`metadata.json` declares GNOME Shell 51 only. After an upgrade the extension
stops loading. Check whether the bug is still present before adding the new
version to `shell-version`.

If you get locked out, `faillock --user "$USER" --reset` clears the counter.

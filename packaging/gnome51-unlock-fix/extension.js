// Works around a GNOME Shell 51 race on the first unlock of a session:
// the fingerprint manager starts with reader type NONE, then learns PRESS while
// the first verification is starting; the resulting soft reset collides with the
// running gdm-fingerprint conversation and the prompt restarts ~30x/s, leaking a
// gdm-password worker each time until GDM runs out of file descriptors.
import GLib from 'gi://GLib';
import {Extension} from 'resource:///org/gnome/shell/extensions/extension.js';
import {getFingerprintManager} from 'resource:///org/gnome/shell/gdm/fingerprintManager.js';
import {ShellUserVerifier} from 'resource:///org/gnome/shell/gdm/userVerifier.js';

const WINDOW_US = 2 * GLib.USEC_PER_SEC;
const MAX_BEGINS = 4;          // begins allowed per window before throttling
const THROTTLE_MS = 2000;

let origBegin = null;

export default class FprintUnlockFix extends Extension {
    enable() {
        // 1. Learn the reader type now, so the first unlock sees no change.
        getFingerprintManager();

        // 2. Safety net: never let the prompt restart faster than ~2x/s.
        if (origBegin)
            return;
        origBegin = ShellUserVerifier.prototype.begin;
        ShellUserVerifier.prototype.begin = async function (...args) {
            const now = GLib.get_monotonic_time();
            this._fpfixBegins = (this._fpfixBegins ?? []).filter(t => now - t < WINDOW_US);
            this._fpfixBegins.push(now);
            const gen = this._fpfixGen = (this._fpfixGen ?? 0) + 1;

            if (this._fpfixBegins.length > MAX_BEGINS) {
                console.warn('fprint-unlock-fix: unlock prompt restarting too fast, throttling');
                await new Promise(r => GLib.timeout_add(GLib.PRIORITY_DEFAULT, THROTTLE_MS, () => {
                    r();
                    return GLib.SOURCE_REMOVE;
                }));
                if (gen !== this._fpfixGen) {   // superseded by a newer begin
                    args[1]?.release?.();       // release the hold, as begin() would
                    return;
                }
            }
            return origBegin.apply(this, args);
        };
    }

    disable() {
        // Kept enabled on the lock screen via session-modes; restore on real disable.
        if (origBegin) {
            ShellUserVerifier.prototype.begin = origBegin;
            origBegin = null;
        }
    }
}

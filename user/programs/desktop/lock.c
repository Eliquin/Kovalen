/*
 * lock.c - locking the screen (Super+L, Lock in the power pop-over,
 * Settings' "Lock Now", or the idle timer).
 *
 * The desktop doesn't draw the lock screen any more (boot hardening
 * item 9, docs/SERVICES.md section 14): it asks the kernel to lock the
 * session (login_lock, SYS_LOGIN's LOGIN_LOCK) and the kernel covers the
 * desktop with the secure screen (`login --secure`), a separate program
 * that takes the screen and every key over the desktop. Only it can see
 * the password and only it may unlock. While locked, the desktop's frames
 * are dropped and it gets no input; when the cover goes away it gets
 * INPUT_EVENT_EXPOSE and draws everything again (lock_exposed).
 *
 * So a desktop that misbehaves - or a program that took it over - can't
 * fake the lock screen, read the password, or unlock.
 */
#include "desktop.h"

static struct {
    bool cannot;                /* the kernel said no: not the session's desktop */
    bool asked;                 /* locked by us; until the cover goes away       */
} lk;

int lock_screen(void)
{
    if (lk.cannot)
        return -EPERM;
    popup_close();
    int r = login_lock();
    if (r == 0) {
        lk.asked = true;
        vkeys_screen_locked();      /* nothing the on-screen keyboard held stays held */
        snip_screen_locked();       /* a capture under way ends: nothing taken */
        return 0;
    }
    if (r == -EPERM)
        lk.cannot = true;           /* a desktop the session didn't start */
    char body[96];
    snprintf(body, sizeof body, "The session couldn't be locked: %s.", error_name(r));
    notify("Can't lock the screen", body, "lock");
    return r;
}

bool lock_requested(void)
{
    return lk.asked;
}

bool lock_possible(void)
{
    return !lk.cannot;
}

void lock_exposed(void)
{
    lk.asked = false;
    lock_unlocked();            /* WM_LOCK's wait after an unlock (main.c) */
    damage_all();
}

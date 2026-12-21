/*
 * rootwork.c - root work from Settings through the system's root dialog
 * (TK5c; wm/protocol.h "ROOT WORK", docs/TOOLKIT.md section 9).
 *
 * Installing and removing apps and creating and deleting accounts need
 * root. Settings used to take root's password in a field of its own and
 * type it into a hidden shell after `sudo`; now it asks the desktop
 * (wm_ask_root), the system's root dialog takes the password - Settings
 * never sees it - and the kernel runs `settings --install-app ...` (or
 * the others) as root. Settings hears only how it ended and looks again
 * at the apps or the accounts. Root itself still runs the commands
 * directly, without a dialog (the pages do that).
 *
 * One request at a time; its page gets the answer through `done`.
 */
#include "settingsapp.h"

static struct {
    uint32_t     request;               /* open, or 0                       */
    uint32_t     next;
    root_done_fn done;
} work = { 0, 1, NULL };

bool root_work_busy(void)
{
    return work.request != 0;
}

int root_work_ask(unsigned action, const char *argument, bool option, root_done_fn done)
{
    if (work.request != 0)
        return -EBUSY;
    uint32_t request = work.next++;
    if (work.next == 0)
        work.next = 1;
    int err = wm_ask_root(app.window, request, action, argument, option);
    if (err < 0)
        return err;
    work.request = request;
    work.done = done;
    return 0;
}

void root_work_answer(const struct wm_choose_info *c)
{
    if (c->mode != WM_CHOOSE_ROOT || c->request != work.request || work.request == 0)
        return;                         /* not ours, or not open */
    root_done_fn done = work.done;
    work.request = 0;
    work.done = NULL;
    if (done != NULL)
        done(c->status);
}

const char *root_work_text(int status)
{
    switch (status) {
    case 0:           return NULL;
    case -ECANCELED:  return "Cancelled: nothing was changed.";
    case -EIO:        return "It didn't work (the dialog said why).";
    case -EBUSY:      return "Another root dialog is open: finish it first.";
    case -EAGAIN:     return "Root's dialog was just closed: try again in a moment.";
    case -ENOSYS:     return "Root's dialog needs the desktop.";
    case -EPIPE:      return "Root's dialog ended without an answer.";
    default:          return "Root's dialog couldn't be used.";
    }
}

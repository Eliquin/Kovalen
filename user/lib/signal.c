/*
 * signal.c - signals for programs (abi/signal.h): installing handlers,
 * and the restorer every handler returns to.
 *
 * THE RESTORER
 * The kernel calls a handler as if the program had called it, with the
 * address of signal_restorer as its return address (struct signal_frame,
 * abi/signal.h). When the handler returns, its `ret` lands here with rsp
 * just past that return address - right above the rest of the frame -
 * and we ask the kernel to put everything back (SIGNAL_RETURN). The
 * kernel finds the frame from rsp, so the restorer must not push
 * anything before the system call. SIGNAL_RETURN does not come back;
 * if the frame was damaged it does (-EINVAL), and the program stops,
 * because there is no sensible place left to continue.
 */
#include "kovalen.h"

__asm__(".text\n"
        ".global signal_restorer\n"
        ".type signal_restorer, @function\n"
        "signal_restorer:\n"
        "    mov $76, %eax\n"           /* SYS_SIGNAL    */
        "    mov $6, %edi\n"            /* SIGNAL_RETURN */
        "    syscall\n"
        "    mov %rax, %rdi\n"
        "    call signal_return_failed\n"
        "    ud2\n");
_Static_assert(SYS_SIGNAL == 76 && SIGNAL_RETURN == 6, "signal_restorer's numbers");

void signal_return_failed(int64_t error);
void signal_return_failed(int64_t error)
{
    char text[64];
    snprintf(text, sizeof text, "a signal frame could not be restored (%s)",
             error_name((int)-error));
    abort_with(text);
}

int signal_handle(int signal, signal_handler_t handler, uint32_t flags)
{
    struct signal_action action = {
        .handler = (uint64_t)(uintptr_t)handler, .mask = 0, .flags = flags,
        .restorer = (uint64_t)(uintptr_t)signal_restorer,
    };
    return signal_action(signal, &action, NULL);
}

int signal_ignore(int signal)
{
    struct signal_action action = { .handler = SIGNAL_IGNORE };
    return signal_action(signal, &action, NULL);
}

int signal_default(int signal)
{
    struct signal_action action = { .handler = SIGNAL_DEFAULT };
    return signal_action(signal, &action, NULL);
}

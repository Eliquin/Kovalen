/*
 * abi/camera.h - the camera, as programs see it: the system call
 * SYS_CAMERA (abi/syscall.h) and what it fills in. Behind it: the camera
 * layer (drivers/camera/camera.c), its privacy rules (camera_access.c,
 * on security/device_access.c) and the USB Video Class driver
 * (drivers/usb/uvc.c). docs/CAMERA.md is the whole picture.
 *
 * Shared by the kernel and the programs: only fixed-size types.
 *
 *   SYS_CAMERA(op, a, b, c)            (c: the 4th argument; the 5th
 *                                      register must be 0, -EINVAL)
 *
 *   op                 a                     b                  c            returns
 *   CAMERA_INFO        struct camera_info *  0                  0            0
 *   CAMERA_OPEN        const struct camera_config *  0          0            a handle
 *   CAMERA_BUFFER      handle                0                  0            a handle (shared memory)
 *   CAMERA_FRAME       handle                struct camera_frame *  timeout ms  0
 *   CAMERA_STATUS      handle                struct camera_status *  0       0
 *   CAMERA_LIST        struct camera_entry *out  max            0            entries in all
 *   CAMERA_STOP        pid                   0                  0            streams stopped
 *   CAMERA_SWITCH      0 on, 1 off           0                  0            0
 *   CAMERA_ASK         0                     0                  0            0
 *   CAMERA_QUESTIONS   struct camera_question *out  max         0            questions in all
 *   CAMERA_ANSWER      question id           CAMERA_ALLOW..     0            0
 *   CAMERA_APPS        struct camera_app *out  max              0            entries in all
 *   CAMERA_SET         const char *subject   0 forget, 1 deny   uid          0
 *   CAMERA_SHOW        question id           portalk's pid      0            0
 *   CAMERA_REPORT      char *out             size               0            length
 * An argument an op doesn't use must be 0 (-EINVAL).
 *
 * SEEING A PICTURE
 *   - CAMERA_OPEN turns the camera on (its light comes on) and gives a
 *     handle (kernel object type 14, RIGHT_READ only: it can't be sent to
 *     another program - the person allowed THIS program). One program at
 *     a time: the camera is in use (-EBUSY) while another holds it;
 *     CAMERA_INFO's rule says who. A stream that is ending (stopped,
 *     failed or closed, its camera still being stopped) is waited for,
 *     up to 10 s, before -EBUSY: closing and opening again at once works. The configuration asks for a size and
 *     a speed (0: the driver's choice - the largest picture up to
 *     1280x720 that comes at 15 frames a second or more, uncompressed
 *     YUY2 where the bus has the room, else Motion JPEG) and the formats
 *     the program can read (CAMERA_FORMAT_*; 0: any).
 *   - The pictures arrive in SHARED MEMORY: CAMERA_BUFFER gives a handle
 *     to it (RIGHT_READ only: SYS_SHM_MAP with MAP_READ alone), holding
 *     CAMERA_SLOTS slots of slot_bytes each (CAMERA_STATUS says). The
 *     kernel writes each picture straight into a slot as it comes off
 *     the bus; nothing is copied again for the program.
 *   - CAMERA_FRAME gives the newest whole picture not given before,
 *     waiting up to `timeout ms` (0: don't wait, -EAGAIN; at most
 *     CAMERA_FRAME_WAIT_MAX_MS): its slot, size, format and sequence
 *     number. The slot is the program's until its next CAMERA_FRAME (or
 *     the handle's end): the kernel never writes into it meanwhile, so
 *     the program reads a whole picture, never half of two. Pictures the
 *     program didn't take in time are replaced by newer ones (counted:
 *     camera_frame.skipped), never stalling the camera.
 *   - YUY2 is 4:2:2 Y0 U Y1 V, `stride` bytes a row; NV12 a Y plane then
 *     interleaved U and V at half height; MJPEG one JPEG picture (its
 *     Huffman tables may be left out: the standard ones of JPEG Annex K
 *     are meant then). A picture that came damaged (the camera said so,
 *     or its size is wrong) is never given.
 *   - The camera goes off (its light too) when the handle is closed or
 *     the program ends, when the person stops it (the indicator's Stop,
 *     CAMERA_STOP), turns the camera off (CAMERA_SWITCH) or takes the
 *     program's permission back: CAMERA_FRAME then says -ECANCELED. If
 *     the camera fails or is unplugged: -EIO (the device is gone or
 *     broken; CAMERA_STATUS's flags say which).
 *
 * WHO MAY USE THE CAMERA - the microphone's rules (abi/audio.h THE
 * MICROPHONE) with answers of its own, kept in the security store's
 * `camera` file:
 *   - OPEN is refused (-EACCES) unless the PERSON allowed the program,
 *     by its subject ("app:NAME", "bin:NAME" or "path:/its/path").
 *     CAMERA_INFO says for the caller: its subject, the access
 *     (CAMERA_ACCESS_*) and the rule that decides, in words. A program
 *     not asked about yet asks with CAMERA_ASK: the desktop shows the
 *     person a system window (`portalk camera ID`). Unanswered questions
 *     make the program, then the account, wait (CAMERA_ASK_QUIET_MS,
 *     doubling up to 32 minutes; -EAGAIN), at most
 *     CAMERA_QUESTIONS_PER_ACCOUNT wait at once (-EBUSY). A service
 *     account (uid 1-999) is refused: no person to ask. No desktop of
 *     the account's person to show it (nobody logged in, a text console
 *     session, another account at the desktop; K699): -EHOSTDOWN at
 *     once, CAMERA_INFO's rule says why. ROOT'S PROGRAMS
 *     USE THE CAMERA WITHOUT A QUESTION (root can read every picture on
 *     the disk anyway); the indicator still shows them. AN AGENT
 *     (abi/agent.h) NEVER GETS THE CAMERA: SYS_CAMERA is not in its lot
 *     at all (-EACCES for every op, CAMERA_INFO included).
 *   - CAMERA_ANSWER is taken only from the system's question window, the
 *     one portalk the desktop named for that question (CAMERA_SHOW, the
 *     desktop's alone), as the person; -EPERM for anyone else.
 *   - CAMERA_APPS lists the remembered answers the caller may see;
 *     CAMERA_SET forgets one (b = 0) or denies it (b = 1) and ends that
 *     subject's stream at once. Forgetting, and denying another subject
 *     than the caller's own, are THE PERSON'S ONLY (Settings or portalk
 *     of the boot image, started by the session's desktop, as the person
 *     logged in, not an agent; -EPERM for anyone else). Any program may
 *     deny itself.
 *   - THE CAMERA SWITCH (CAMERA_SWITCH): off, no program gets a picture
 *     (OPEN says -EACCES with the rule "the camera is turned off") and an
 *     open stream ends at once. Kept across restarts (the security
 *     store's `camera-switch` file). Turning it off is open to every
 *     program (not agents); turning it ON is the person's only, as
 *     forgetting above, and in the security log.
 *   - CAMERA_LIST shows who uses the camera now (open to all programs but
 *     agents): the desktop's indicator reads it every second. A program
 *     whose stream ended within CAMERA_RECENT_MS is listed too, with
 *     streams = 0. CAMERA_STOP ends program `pid`'s stream (the volume's
 *     rule: root or the person logged in; -ESRCH if it has none).
 *   - CAMERA_REPORT: the camera report (`camera report`): every USB video
 *     device, its interfaces, alternate settings, endpoints, formats,
 *     sizes and speeds, its privacy shutter, and a verdict. Root only
 *     (-EPERM); -ERANGE when cut to `size`.
 * -ENODEV from OPEN and ASK: no camera.
 */
#ifndef ABI_CAMERA_H
#define ABI_CAMERA_H

#include <stdint.h>

/* Operations (SYS_CAMERA's first argument). */
#define CAMERA_INFO         0u
#define CAMERA_OPEN         1u
#define CAMERA_BUFFER       2u
#define CAMERA_FRAME        3u
#define CAMERA_STATUS       4u
#define CAMERA_LIST         5u
#define CAMERA_STOP         6u
#define CAMERA_SWITCH       7u
#define CAMERA_ASK          8u
#define CAMERA_QUESTIONS    9u
#define CAMERA_ANSWER       10u
#define CAMERA_APPS         11u
#define CAMERA_SET          12u
#define CAMERA_SHOW         13u
#define CAMERA_REPORT       14u
#define CAMERA_OP_END       15u         /* ops are 0 .. CAMERA_OP_END - 1   */

/* Limits. */
#define CAMERA_SLOTS                3       /* pictures in the shared memory */
#define CAMERA_FRAME_MAX_BYTES      (8u * 1024 * 1024)   /* one slot, at most */
#define CAMERA_WIDTH_MAX            4096u
#define CAMERA_HEIGHT_MAX           4096u
#define CAMERA_FRAME_WAIT_MAX_MS    5000u
#define CAMERA_RECENT_MS            3000u   /* ended, still listed           */
#define CAMERA_LIST_MAX             8u
#define CAMERA_REPORT_MAX           (64u * 1024)
#define CAMERA_SUBJECT_MAX          48      /* with its 0                    */
#define CAMERA_APPS_MAX             64      /* remembered answers            */
#define CAMERA_QUESTIONS_MAX        8
#define CAMERA_APPS_PER_ACCOUNT     16
#define CAMERA_QUESTIONS_PER_ACCOUNT 2
#define CAMERA_ASK_BUDGET           3
#define CAMERA_ASK_WAIT_MS          120000u
#define CAMERA_ASK_QUIET_MS         30000u

/* CAMERA_ANSWER's answers */
#define CAMERA_DENY                 0u
#define CAMERA_ALLOW                1u
#define CAMERA_NOT_NOW              2u

/* Formats (camera_config.formats is a mask of these; camera_frame.format
 * is one of them). */
#define CAMERA_FORMAT_YUY2          (1u << 0)   /* 4:2:2, Y0 U Y1 V           */
#define CAMERA_FORMAT_NV12          (1u << 1)   /* 4:2:0, Y plane, UV plane   */
#define CAMERA_FORMAT_MJPEG         (1u << 2)   /* one JPEG per picture       */
#define CAMERA_FORMATS_KNOWN        (CAMERA_FORMAT_YUY2 | CAMERA_FORMAT_NV12 | CAMERA_FORMAT_MJPEG)

struct camera_config {
    uint32_t width, height;         /* 0: the driver's choice; else the
                                       largest at most this                  */
    uint32_t fps;                   /* 0: the fastest up to 30; else at most  */
    uint32_t formats;               /* CAMERA_FORMAT_* the program reads; 0: any */
    uint32_t flags;                 /* 0                                      */
    uint32_t reserved[3];           /* 0                                      */
};

_Static_assert(sizeof(struct camera_config) == 32, "ABI: camera_config");

struct camera_frame {
    uint64_t sequence;              /* 1, 2, 3... pictures since OPEN         */
    uint64_t time_ns;               /* CLOCK_ID_MONOTONIC when it was whole   */
    uint32_t slot;                  /* 0 .. CAMERA_SLOTS - 1                  */
    uint32_t offset;                /* slot * slot_bytes, in the buffer       */
    uint32_t bytes;                 /* its size                               */
    uint32_t format;                /* one CAMERA_FORMAT_*                    */
    uint32_t width, height;
    uint32_t stride;                /* bytes a row (YUY2, NV12's Y); 0: MJPEG */
    uint32_t skipped;               /* newer ones replaced pictures since the
                                       last one given                         */
    uint32_t reserved[4];
};

_Static_assert(sizeof(struct camera_frame) == 64, "ABI: camera_frame");

/* camera_status.flags */
#define CAMERA_STREAM_RUNNING   (1u << 0)   /* pictures are coming             */
#define CAMERA_STREAM_STOPPED   (1u << 1)   /* the person stopped it, turned the
                                               camera off, or took the
                                               permission back                 */
#define CAMERA_STREAM_BROKEN    (1u << 2)   /* the camera failed               */
#define CAMERA_STREAM_GONE      (1u << 3)   /* the camera was unplugged        */

struct camera_status {
    uint64_t frames;                /* whole pictures since OPEN              */
    uint64_t given;                 /* ... taken by the program               */
    uint64_t skipped;               /* replaced before the program took them  */
    uint64_t damaged;               /* thrown away: the camera said damaged,
                                       or the size was wrong                  */
    uint64_t time_ns;               /* when the last whole one came           */
    uint32_t flags;                 /* CAMERA_STREAM_*                        */
    uint32_t format;                /* one CAMERA_FORMAT_*                    */
    uint32_t width, height;
    uint32_t interval_100ns;        /* the speed agreed with the camera       */
    uint32_t fps_x100;              /* measured, over the last ~2 s           */
    uint32_t slot_bytes;
    uint32_t slots;                 /* CAMERA_SLOTS                           */
    char     device[48];            /* "Integrated Camera (04f2:b6dd)"        */
    uint32_t reserved[6];
};

_Static_assert(sizeof(struct camera_status) == 144, "ABI: camera_status");

struct camera_entry {
    int64_t  pid;                   /* 0: the kernel itself (its tests)       */
    uint32_t uid;
    uint32_t streams;               /* 0: ended in the last CAMERA_RECENT_MS  */
    uint64_t since_ns;              /* CLOCK_ID_MONOTONIC: when it started    */
    char     name[40];              /* the program's name                     */
    char     subject[CAMERA_SUBJECT_MAX];  /* "app:NAME", "bin:NAME" ...      */
};

_Static_assert(sizeof(struct camera_entry) == 112, "ABI: camera_entry");

/* camera_info.flags */
#define CAMERA_PRESENT      (1u << 0)   /* a camera Kovalen can use is there  */
#define CAMERA_IN_USE       (1u << 1)   /* a program has it now               */
#define CAMERA_OFF          (1u << 2)   /* the camera switch is off           */
#define CAMERA_BROKEN       (1u << 3)   /* the camera failed until replugged  */
#define CAMERA_SHUTTER      (1u << 4)   /* its privacy shutter is closed
                                           (the camera reports it: UVC's
                                           privacy control)                   */
#define CAMERA_SWITCH_UNREAD (1u << 5)  /* with CAMERA_OFF: the stored switch
                                           can't be read yet, so the camera
                                           counts as off until it can          */

/* camera_info.access: may the CALLER use the camera? */
enum camera_access {
    CAMERA_ACCESS_ALLOWED = 1,      /* the person allowed it (or root)        */
    CAMERA_ACCESS_DENIED,           /* the person said no (Settings undoes it) */
    CAMERA_ACCESS_NOT_ASKED,        /* CAMERA_ASK asks the person             */
    CAMERA_ACCESS_ASKING,           /* a question is waiting for the person   */
    CAMERA_ACCESS_QUIET,            /* asked lately, unanswered: quiet_ms     */
    CAMERA_ACCESS_REFUSED,          /* no one can allow it: `rule` says why   */
};

struct camera_info {
    uint32_t flags;                 /* CAMERA_*                               */
    uint32_t access;                /* enum camera_access                     */
    uint32_t streams;               /* open now (0 or 1)                      */
    uint32_t quiet_ms;              /* ACCESS_QUIET: until it may ask again   */
    char     device[48];            /* the camera's name, "" if none          */
    char     subject[CAMERA_SUBJECT_MAX];  /* who the caller counts as        */
    char     rule[96];              /* in words: what decides                 */
    char     user[40];              /* who has it now (the subject's name), "" */
    uint32_t opened;                /* streams opened since boot              */
    uint16_t vendor, product;       /* its USB ids (0: none)                  */
    uint64_t last_ns;               /* CLOCK_ID_MONOTONIC: when one was last
                                       open (0: never)                        */
};

_Static_assert(sizeof(struct camera_info) == 264, "ABI: camera_info");

#define CAMERA_QUESTION_WAITING  1u

struct camera_question {
    uint32_t id;
    uint32_t uid;                   /* the account asked for                  */
    int64_t  pid;                   /* the program that asked                 */
    uint64_t asked_ns;              /* CLOCK_ID_MONOTONIC                     */
    uint32_t state;                 /* CAMERA_QUESTION_WAITING                */
    uint32_t reserved;
    char     subject[CAMERA_SUBJECT_MAX];
    char     program[40];           /* its name                               */
};

_Static_assert(sizeof(struct camera_question) == 120, "ABI: camera_question");

/* camera_app.flags */
#define CAMERA_APP_ALLOWED  (1u << 0)       /* else: denied                    */
#define CAMERA_APP_IN_USE   (1u << 1)       /* has the camera now              */

struct camera_app {
    uint32_t uid;
    uint32_t flags;                 /* CAMERA_APP_*                           */
    uint64_t reserved;
    char     subject[CAMERA_SUBJECT_MAX];
};

_Static_assert(sizeof(struct camera_app) == 64, "ABI: camera_app");

#endif

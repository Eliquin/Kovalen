/*
 * program_note.c - see program_note.h.
 */
#include "lib/program_note.h"
#include "lib/string.h"
#include "abi/program.h"

void program_note_scan_start(struct program_note_scan *scan)
{
    scan->marked = false;
    scan->conflicting = false;
    scan->abi = 0;
    scan->minor = 0;
}

void program_note_scan_segment(struct program_note_scan *scan, const void *notes, size_t size)
{
    const uint8_t *p = notes;
    size_t at = 0;
    while (size - at >= 12) {
        uint32_t header[3];                 /* namesz, descsz, type */
        memcpy(header, p + at, sizeof header);
        size_t body = at + 12;
        uint64_t name_room = ((uint64_t)header[0] + 3) & ~3ull;
        uint64_t desc_room = ((uint64_t)header[1] + 3) & ~3ull;
        /* (Both rooms are below 2^33: no sum here can wrap.) */
        if (name_room > size - body || desc_room > size - body - name_room)
            return;                         /* runs past the segment: the walk ends */
        const uint8_t *name = p + body, *desc = p + body + name_room;
        bool ours = header[0] == KOVALEN_NOTE_NAME_SIZE && header[1] == 4 &&
                    memcmp(name, KOVALEN_NOTE_NAME, KOVALEN_NOTE_NAME_SIZE) == 0;
        uint32_t value = 0;
        if (ours)
            memcpy(&value, desc, sizeof value);
        if (ours && header[2] == KOVALEN_NOTE_PROGRAM) {
            if (!scan->marked) {
                scan->marked = true;
                scan->abi = value;
            } else if (value != scan->abi) {
                scan->conflicting = true;
            }
        } else if (ours && header[2] == KOVALEN_NOTE_MINOR && value > scan->minor) {
            scan->minor = value;
        }
        at = body + (size_t)(name_room + desc_room);
    }
}

bool program_abi_runs(uint32_t abi, uint32_t minor)
{
    if (abi < KOVALEN_NOTE_ABI_MIN || abi > KOVALEN_NOTE_ABI)
        return false;
    return abi < KOVALEN_NOTE_ABI || minor <= KOVALEN_NOTE_ABI_MINOR;
}

bool program_note_scan_runs(const struct program_note_scan *scan)
{
    return scan->marked && !scan->conflicting && program_abi_runs(scan->abi, scan->minor);
}

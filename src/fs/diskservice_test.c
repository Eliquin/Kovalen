/*
 * diskservice_test.c - the kernel's checks on what the disk service asks
 * (fs/storage.c's storage_mount_service, docs/SERVICES.md section 15).
 * The tests with diskk itself running are in phase C.
 */
#include "test/ktest.h"
#include "fs/storage.h"
#include "fs/diskservice.h"
#include "lib/errno.h"

KTEST(disk_service_places_are_new_names_directly_under_root)
{
    KCHECK(storage_place_allowed("/backup"));
    KCHECK(storage_place_allowed("/Photos_2026"));
    KCHECK(storage_place_allowed("/a-b"));
    KCHECK(storage_place_allowed("/abcdefghijklmnopqrstuvwxyz012345"));     /* 32 */
    KCHECK(!storage_place_allowed("/abcdefghijklmnopqrstuvwxyz0123456"));   /* 33 */
    KCHECK(!storage_place_allowed(""));
    KCHECK(!storage_place_allowed("/"));
    KCHECK(!storage_place_allowed("backup"));
    KCHECK(!storage_place_allowed("/back/up"));
    KCHECK(!storage_place_allowed("/../bin"));
    KCHECK(!storage_place_allowed("/back up"));
    KCHECK(!storage_place_allowed("/backup."));
    /* The kernel's own names, and the system's folders (any case). */
    KCHECK(!storage_place_allowed("/disk"));
    KCHECK(!storage_place_allowed("/disk7"));
    KCHECK(storage_place_allowed("/disks"));
    KCHECK(!storage_place_allowed("/bin"));
    KCHECK(!storage_place_allowed("/BIN"));
    KCHECK(!storage_place_allowed("/home"));
    KCHECK(!storage_place_allowed("/Config"));
    KCHECK(!storage_place_allowed("/res"));
    KCHECK(!storage_place_allowed("/tmp"));
    KCHECK(storage_place_allowed("/binary"));
}

KTEST(disk_service_mount_refuses_unknown_volumes_and_system_places)
{
    /* The test thread is no process at all; the user-side checks are in
     * servicetest. A refused attach changes nothing. */
    KCHECK(!disk_service_attached());
    KCHECK_EQ(storage_mount_service("nosuchdisk", 1, "", false, (char[256]){ 0 }), -ESTALE);
    KCHECK_EQ(storage_mount_service("nosuchdisk", 1, "/bin", false, (char[256]){ 0 }), -EINVAL);
}

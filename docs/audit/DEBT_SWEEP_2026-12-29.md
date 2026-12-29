<!-- The staleness sweep of PLAN.md's debt rows (29 December 2026): every open row checked against the code at 4365626, read only, by a fresh agent; the status changes it found were applied to PLAN.md in the same commit. -->
# PLAN.md debt staleness sweep (wip/audit-lib @ 4365626, read-only, 29 Dec 2026)

Scope: 317 rows with no done marker anywhere, plus 25 rows that hold a ~~/**Done** part but whose
status still says open/in part (second list). Record rows K878/K879/K881/K886/K888 are "fixed" lists.

## Counts (342 rows judged)
STILL OPEN 247 | PARTLY FIXED 21 | FIXED BUT NOT MARKED 12 | OBSOLETE/duplicate 4 | NEEDS OWNER/LEGION 55 | n/a 4

## Actionable: FIXED IN CODE BUT NOT MARKED (12)
K12 shell in user space (kosh, /bin), sessionk; kernel shell only as rescue console
K15 toolkit TK0-TK10 done
K109 remainder (light theme) done: themes + System Monitor on kui
K261 remainder (Files' copies, shared service) = transferk
K342 mpegvideo in user/musl/ffmpeg.mk:86,90 (row says Done, status "open")
K372 status says "Resolved in G5" (src/fs/vfs_test.c)
K424 agent firewall subject implemented (firewall.c:519/954/1436, e686041)
K549 Transfers asks Replace/Keep both/Skip (docs/TRANSFERS.md:57-66, transferk TJ_ASK)
K570 built, approved, Legion-checked
K871 owner decided; CLAUDE.md has the rule
K878, K879 record rows: everything answered, open part moved to K880

## Actionable: OBSOLETE / duplicates (4)
K100 = K863 (global sched_wait_lock); K361 = K864 (spinlock fairness; it is TTAS now);
K840 = K875 (TLB shootdowns/PCID); K234's remaining PI part = K808 (close K234).
Also: K240 is a decided won't-do with status "open" (mark decided); K660 is already
**closed** (bold status). Status wording to fix: K409 -> "in part".

## Assigned items: are they really open? (checked in code)
K889: every sub-item checked is still open: agent_reason_ok passes C1/U+200B-D/U+2028 (abi/agent.h:375);
  SECURITY_STATUS_DEFAULT_ROOT given to everyone (security/service.c:587); security_service_done
  checks only result>0 (service.c:363); SYS_FS_SYNC still "()" in abi/syscall.h:75 while
  syscall_file.c:563 takes a path; LINK_READ cap 0 -> -EINVAL (syscall_file.c:681); LOG_WRITE copies
  n bytes regardless of NUL (program_log.c:186-188); INIT_LOG cleans only <0x20/0x7f
  (syscall_process.c:693-698); incoming network: only socket creation is grant-gated (net/netaccess.c:141).
  Not individually checked but written at HEAD today with nothing after it: escalation records,
  EACCES rule code, agent field in records, FILE_OPEN window, agents outliving accounts, ids across
  boots, input_read -EFAULT, PORT_RECEIVE, agent_spawn pointers/size asserts, net_service_check_address/
  zone names, minor number, kovalen.h headers lock, abi-v1 coverage. None found already done.
K859 remainder: open. sys_sched (proc/syscall_thread.c:467-474) checks process_priority() then
  calls process_set_priority() separately; nothing sets a spawned program's priority from the agent.
K861: open (only global caps, proc/process.c:788,1552).
K872: open (no canonical-RIP check, return by iretq after swapgs in user_entry.asm).
K876 sub-items, all open: boot CPU IST stacks are .bss arrays with no guard (arch gdt.c:75-77);
  irq_register's KASSERT checks run before handlers_lock (idt.c:243-247); xAPIC ICR written after the
  pending-bit guard runs out (lapic.c:314-317); no stale-MSI or nested-NMI handling found;
  context_switch.asm header still says "Stage 4 adds" FPU; CR4 FSGSBASE/PCE/PKE never cleared.
K868 remainder: open: futex_wake_name(&then) keyed by a maybe-reused object (syscall_thread.c:236);
  IPI sent without checking an already-set need_resched (sched.c:536, 1114).
K843: open (vmm.h:255-257 says empty tables stay).
K887 sub-items, all open: PBKDF2 no 0-iteration/counter check (lib/sha256.c:166);
  aes_xts_init takes equal halves (aes_xts.c:324); aes_xts_test.c has vector 10 only; canary falls back
  to RDTSC without RDSEED (stack_protector.c:52-64); random_bytes always takes the path through bytes().
  Crash-in-crash marker, klog_print_recent copy, benchmarks, line-editor UTF-8, wipes: row written
  today (50f964b); the later 258db56 fixed only random_init/progress, not these.
K882 sub-items, all open: efi_vars has no pure decode function (read_secure_boot inline,
  boot/efi_vars.c:271); pmm still panics on overlap (mm/pmm.c:330); boot_stage_hung_worker_holds_up_no_other
  unchanged (boot_stage_test.c:178); no lockdown fault hook or hang-answer KTEST found. The
  RMRR choice still needs the owner.

## Per row (SO still open, PF partly, FX fixed not marked, OB obsolete, NO owner/Legion)
K12 FX Shell is user space (user/programs/kosh, commands in /bin), session manager is sessionk; kernel shell kept only as rescue console (G8d)
K15 FX Toolkit TK0-TK10 done (user/kui, docs/TOOLKIT.md); CLAUDE.md says it closes K15
K21 SO tooling: still gcc trace-pc + home driver
K31 SO DHCP unauthenticated; no static address (K149)
K32 SO no 802.11w
K34 SO HT Control frames not parsed
K37 SO fuzzers keep state
K38 SO wifi.c state machine not fuzzed (tools/fuzz/net/fuzz_wifi.c only parses beacons)
K45 SO accepted (documented)
K53 SO later
K55 PF keepfiles/encrypted vault keep accounts on the stick; with no writable disk still RAM only (src/session/homes.c:477)
K59 SO running programs not rechecked
K61 SO identity DMA addresses
K62 SO global IOMMU invalidation (when profiled)
K63 SO IOMMU units left off in edge cases
K64 SO graphics unit off (no GPU driver)
K71 SO kernel rescue shell's shell_split (src/shell/users.c:108 etc.) still unfuzzed; no tools/fuzz target
K81 SO accepted
K92 SO MEMORY_EXEC -EPERM (src/proc/process_memory.c:1259,1422)
K97 PF pipes/redirection done in kosh (user/programs/kosh/parse.c:273-277); SIGTERM->EXIT_KILLED kept by design (abi/signal.h:246): close or reword
K100 OB duplicate of K863 (same global sched_wait_lock, src/sched/sched.c:231); fold into K863
K101 SO accepted
K102 NO Legion confirmation
K106 SO no PCH temperature
K107 SO no AMD sensors
K110 SO no I/O APIC (see K874)
K112 SO one vector per queue
K113 SO LPIB polling (hda.c:35); no BDL IOC
K114 NO Legion (MSI on RTL8168/e1000e)
K115 SO linear resampler for playback (mixer.c:28)
K117 NO Legion
K118 SO audio_refill_now not driven by HDA interrupt
K119 SO accepted
K120 SO no vblank (no GPU driver)
K122 SO no workspaces, no icon pixels
K125 SO watchdog 1 s poll (MSR rule)
K128 NO Legion logs to tune
K129 SO no NVMe AER
K130 SO pinned shim/Limine (process item)
K131 SO Limine still v9.6.7 (GNUmakefile:26)
K132 SO Limine 9: editor can't open entries
K133 SO no measured boot
K134 SO trusts Limine's hash check
K147 SO startup apps only from desktop
K149 SO no static IP (settings/page_network.c:428 says so)
K150 SO DNS per person
K152 PF Power page (settings/page_power.c) and accent/theme (page_appearance.c) exist; left: screen-off/sleep timers, output-device choice
K159 SO accepted
K160 SO accepted
K161 SO accepted
K162 SO later
K163 SO when touched
K165 SO Kondensar zip/tar/gz only (user/lib/kondensar)
K166 SO no zip encryption
K168 SO still no times/exec bits (kz_extract.c:507); now unblocked by K236's SYS_FILE_TIMES
K169 SO parser not in a helper
K173 SO accepted
K174 SO accepted
K175 SO accepted
K177 SO SCI on PIC lines only
K178 SO one polled EC
K179 SO no _PTS
K180 NO revisit on hardware
K181 SO ACPICA fuzz crashes (upstream)
K182 SO with K132
K184 NO Legion data/next boot
K185 SO fixed low-battery levels
K186 SO if it bothers
K188 SO test-only, no action
K189 SO 2 batteries max
K191 SO SYS_DIR_READ one entry per call (abi/syscall.h:69)
K192 SO accepted
K193 SO if it bothers
K194 SO no change notifications
K195 SO accepted
K196 NO Legion
K197 SO PTYP not checked
K198 NO Legion brightness check
K199 SO accepted
K200 SO if it bothers
K201 SO accepted
K202 SO accepted
K204 SO _CST not re-read on Notify (owner: later, K258)
K205 SO accepted
K206 SO accepted
K207 SO accepted
K208 NO Legion
K209 SO IPI wakes (also K876 monitor_line)
K210 SO accepted
K211 NO measure on Legion
K212 SO accepted
K213 NO Legion partly confirmed
K214 SO accepted
K217 SO font tooling
K218 SO accepted
K219 SO accepted
K220 SO SIGNAL_STACK_MIN 2048 vs AVX-512 frame (abi/signal.h:324)
K224 SO accepted
K225 SO accepted
K227 SO accepted
K234 OB robust part fixed; PI part is K808 verbatim - mark K234 done, keep K808
K236 PF times done (SYS_FILE_TIMES); inode numbers still path hash
K240 NO owner decided won't-do (no fork), status still "open": mark decided/closed
K247 SO no guard pages in arena
K248 NO re-measure on Legion
K249 SO approved for now
K330 SO QEMU TCG bug (external)
K331 NO owner/licensing (settled for stick by K332)
K333 SO decoders not bit-checked
K253 NO owner/Legion power
K256 SO no I2C/HID-over-I2C driver in src/drivers (message part done)
K258 NO owner: later
K275 SO accepted
K335 SO frames copied twice
K345 NO measure on Legion
K346 SO video player limits
K357 SO bitmap pmm
K358 SO later
K361 OB superseded by K864 (spinlock is TTAS now; same fairness item) - fold into K864
K362 SO later
K365 SO Wi-Fi race flake (not verifiable read-only)
K366 PF syscalls done; initk groups, Task Manager groups not there (no rgroup in user/programs/initk, taskmgr)
K368 NO Legion / Secure Boot work
K372 FX status says "Resolved in G5": page_cache_put kept list, KTESTs in src/fs/vfs_test.c - mark done
K380 PF history graph pads 10% (sysmon/ui.c paint_history), so minimum no longer at zero; no 2 W minimum span
K381 NO Legion power report
K382 SO FAT32 write speed
K383 SO linear FAT/exFAT lookup
K384 SO ext4 stat cost
K385 SO FAT delete barrier
K386 NO owner
K387 SO rgroup cap test tolerance flake
K388 SO overlapping writers
K389 SO no driver calls iommu_on_stop (only src/drivers/iommu/)
K390 NO Legion
K391 NO Legion
K392 NO Legion
K393 SO QD1 bounce copy
K394 SO xHCI lock held 20 s
K395 NO owner
K396 SO console still copies per line; re-found by audit 4 (K883)
K397 SO accepted
K398 SO power kit gaps
K399 PF Wi-Fi part done; sound thread wakeups open
K402 SO no real-NIC TCP bench
K406 SO basic power save
K407 SO no HT/VHT rates
K408 NO owner: when undeclared apps lose network
K414 SO accepted
K415 SO accepted
K416 NO Legion
K418 PF Firewall page shows profiles and recent drops (settings/page_firewall.c); no app rules/blocks/explain UI
K424 FX agent rules implemented (src/net/firewall.c:519,954,1436; firewall_rules_test.c:278; e686041 G8); no -ENOSYS left
K428 NO owner
K429 SO no named tool capabilities
K433 NO Legion MSI-X
K438 NO Legion
K439 PF per-boot anchor done; TPM/off-disk anchor open
K445 SO bench layout sensitivity
K446 NO Legion
K530 SO inspector program's own switch
K531 SO static kui growth
K533 SO Terminal scale
K534 SO Task Manager GPU
K535 SO Users page
K536 SO App history
K537 SO Efficiency mode
K540 SO dump file
K543 SO Music tag editing
K545 SO static Settings table
K546 SO Files tabs
K547 SO details pane
K548 SO group by
K549 FX Transfers asks Replace/Keep both/Skip (docs/TRANSFERS.md:57-66; transferk/main.c:554,616,733 TJ_ASK; replaced files to Trash)
K556 SO Notepad tabs
K557 SO session restore
K558 SO spell check
K560 SO font sizes
K561 SO Notepad text meaning
K568 SO rename field still look_edit (desktop/icons.c:118,263)
K570 FX built, approved, checked on Legion (status says so); only a no-menu-bar app check on Legion left - mark done
K575 SO no document element
K576 SO look drawers
K580 SO lock screen doesn't read locked account's high contrast (login/ has only its own toggle)
K581 SO Classic layout
K610 SO egui (next)
K656 NO Legion battery figure
K612 NO owner
K613 SO Kovalen-apps build
K614 SO waiter fix
K621 SO size
K623 SO untested parts
K624 SO open cost
K642 SO C# SDK outside repo
K643 SO Process.Start (no fork)
K644 SO no ICU/OpenSSL
K646 NO Legion
K647 SO licenses
K648 SO cookie writable
K650 SO start time
K651 SO watch
K660 - status "**closed**" (bold) - already closed; only my filter caught it
K661 SO agents don't record
K663 SO console can't answer mic ask
K664 SO COEF verbs
K667 SO QEMU no jack
K668 NO Legion
K690 SO no photo/video (owner choice)
K691 SO no USB hub support (src/drivers/usb has no hub code)
K692 SO one page per interval
K693 SO bulk cameras
K694 NO Legion
K695 SO one camera
K696 SO no controls
K697 SO full-size MJPEG decode
K698 NO owner
K699 SO console can't answer camera ask
K700 SO thread names
K701 SO no IME
K702 SO no clipboard notification (no such op in src/abi)
K703 SO winit drops
K760 SO reopened (ramfs unlink of open file)
K761 SO media keys
K762 NO owner
K771 SO later
K772 SO no sleep
K773 SO login meaning tree unused
K780 SO no click sound
K781 SO no OSK on lock
K782 SO lock keys
K783 NO owner decides
K785 SO word suggestions
K786 SO keyboard move
K787 NO Legion
K789 NO owner decides
K790 NO Legion
K791 SO no full-screen magnifier
K792 SO global zoom keys
K793 SO lens follows pointer only
K794 SO no lens on lock
K796 NO Legion
K797 SO Snip window way
K798 SO Snip tools (owner choice)
K799 SO shortcut targets
K805 SO Add to desktop
K806 SO no shared DNS cache
K807 SO no static ARP
K808 SO no PI mutex (keep; absorb K234's PI part)
K809 SO no USB audio
K810 SO test flake
K801 SO later (Share)
K802 NO Kovalen-apps (not in this repo; can't check)
K804 NO Legion
K680 SO no shell meaning tree (desktop/volume.c:34)
K742 SO QEMU timer drift
K812 SO volume identity
K813 SO small-file speed
K814 SO journal location
K815 SO journal kind
K816 SO Last kept in memory
K817 SO history list
K818 SO grant window
K820 SO undo race
K821 SO notify left out
K836 SO no ASLR
K839 SO no streaming DMA
K841 SO medium slabs no guard
K842 SO aligned scan from word 0 under lock (src/mm/pmm.c:660-686)
K843 SO empty tables left (src/mm/vmm.h:255-257 says so)
K846 SO flake
K847 SO Human Only part 1 not built (no code)
K848 SO part 2 not built
K849 SO part 3 not built
K850 SO design limit
K852 SO no Settings switch
K853 SO unconfirmed
K859 PF agents-only-lower done; check+set not atomic (syscall_thread.c:467-474 reads then process_set_priority), service-spawned priority, owner floor open
K861 SO only global caps (src/proc/process.c:788,1552)
K862 SO global poll lock
K863 SO global sched_wait_lock
K864 SO TTAS spinlock
K865 SO futex rwsem
K866 SO interactivity
K867 SO scheduler features
K868 PF roll_period/profile/poll.h done; futex_wake_name reuse (syscall_thread.c:236), IPI despite need_resched (sched.c:536,1114) open
K869 SO server mode
K871 FX owner decided 29 Dec, CLAUDE.md updated; status "decided" - mark closed
K872 SO no canonical RIP check on syscall return (user_entry.asm)
K873 NO owner (MCE MSRs)
K874 SO no I/O APIC
K875 SO TLB shootdown cost
K876 SO all checked sub-items open (see below)
K879 FX record row: every point answered/fixed, (4) moved to K880 - mark done
K880 SO qualification campaign
K882 SO all sub-items open (see below); RMRR owner choice open
K883 NO measure on Legion first
K884 SO headless boot
K885 SO design limits recorded (accepted?)
K887 SO all checked sub-items open (see below)
K889 SO all checked sub-items open (see below)
K844 SO flake
K840 OB duplicate of K875 (TLB shootdown batching/PCID) - fold
K751 NO owner rule
K463 SO abi-v1 header still hand-written (tests/abi-v1/abiv1.h)
K465 NO owner: SIGPIPE (none sent in src/net)
K471 SO inherent
K474 NO Legion
K475 SO no affinity call
K477 SO no revocation
K478 SO measure
K482 PF in part (desktop scaling)
K489 SO Lua binding scope
K490 SO runner copy
K491 NO owner
K526 NO Legion PC2
K502 SO thresholds fixed
K479 SO later
K109 FX remainder "no light theme, System Monitor dark only": light theme in res/themes, System Monitor on kui follows it - mark fully done
K141 SO sessionk still user = "root" (res/services/sessionk.conf:26)
K151 SO remainder: no airplane mode / metered / per-adapter flags
K164 SO remainder: no kernel change notifications (Files polls mtime)
K239 PF console not waitable (status already partly done)
K241 PF wall-clock step and CPU-time timers left
K242 PF real POSIX sh later (owner)
K243 SO accepted; named semaphores wait on K236 inode numbers
K245 PF EPOLLET etc. left (owner decision)
K246 NO seals need owner decision
K261 FX remainder "Files' own copies and the shared service" = transferk (TR1-TR6; files/jobs.c, commands.c use transferk) - mark done
K262 SO remainder: no text/picture drag formats
K342 FX status "open" but Done: mpegvideo in user/musl/ffmpeg.mk:86,90 - mark done
K409 PF per-peer records and switch done; DNS names, TIME_WAIT end, UI left (status says open: make "in part")
K430 PF remainder: agents boot-only, no in-rules (overlaps K889), no budgets, path grants
K527 NO owner's `cpus locks` on next image
K569 SO Run box has no Browse
K588 NO owner: measure on Legion first
K710 NO Legion
K711 PF in part; owner chose (a)
K712 PF in part
K870 PF in part (mitigation gaps listed)
K878 FX record row: findings fixed/answered, open part moved to K880 - mark done
K881 - record row (fixed list); its open items are K882
K886 - record row (fixed list); open items are K887
K888 - record row (fixed list); open items are K889

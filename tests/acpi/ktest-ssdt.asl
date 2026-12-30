/*
 * ktest-ssdt.asl - an SSDT for the kernel tests of the AML interpreter
 * (src/drivers/acpi/aml_test.c). tests/run-tests.sh gives it to QEMU with
 * -acpitable, so the test machine has what a laptop's firmware has:
 *
 *   \_SB.KEC0   an embedded controller - NOT PNP0C09, so the boot leaves
 *               it alone; a test attaches Kovalen's EC driver to it over a
 *               simulated EC (aml_test.c). Its _REG sets ECON, as real
 *               firmware does; its _Q50/_Q51/_Q52 notify the battery, the
 *               adapter and the lid
 *   \_SB.KBAT   a battery (PNP0C0A): _STA, _BIF, _BIX, _BST
 *   \_SB.KAC0   an AC adapter (ACPI0003): _PSR
 *   \_SB.KLID   a lid (PNP0C0D): _LID
 *   \_SB.KTS1   an Intel DPTF temperature sensor (INT3403) with a name
 *               (_STR): its _TMP answers what the tests set (KTST.STMP),
 *               or fails (a division by zero) when they ask it to
 *   \_SB.KTS2   another INT3403 without a _TMP (a charger participant)
 *   \_TZ.KTZ0   an ACPI thermal zone: _TMP 45.0 C, _CRT 100.0 C
 *   \_TZ.KTZ1   a thermal zone whose _TMP the tests set (KTST.ZTMP, 40.0 C
 *               until then), _HOT 90.0 C and _CRT 95.0 C: the critical
 *               shutdown and the _HOT warning (thermal.c, thermal_test.c)
 *   \_SB.KPEG   a PCI Express root port's power for D3cold, as the
 *               Legion's \_SB.PCI0.PEG0 has it for the NVIDIA GPU: _PR3
 *               names the power resource \_SB.KPG0, whose _ON/_OFF the
 *               tests count (KTST.PGON/PGOF) and whose _STA follows them
 *               (src/drivers/dgpu.c, dgpu_test.c)
 *   \_SB.KGFX.KLCD  a display with a backlight: _BCL (AC 80, battery 50,
 *               levels 0-100 by 10), _BQC (KTST.BQCV)
 *               (src/drivers/acpi/thermal.c reads these four, read only)
 *   \_SB.KTST   helpers: NTFY (Notify a device on request), WLID (AML
 *               writing an EC register), SPIN (a loop that never ends:
 *               the loop limit must stop it), STMP (KTS1's temperature
 *               and whether its _TMP fails), MRD4/MWR4 (a dword of
 *               physical memory through a region declared inside the
 *               method: acpi_os.c's kept mappings), LOOP (a While loop
 *               of Arg0 rounds: the interpreter's speed, platform_bench.c),
 *               HOLD (busy for Arg0 ms without leaving the interpreter),
 *               MUTX with HMTX (hold it Arg0 ms, sleeping) and AMTX
 *               (Acquire it "forever"): the waits acpi_os.c cuts and the
 *               ones it never cuts (K1053); GPEC counts \_GPE._L0D;
 *               PCFR/CMRD (PCI configuration through 0xCF8/0xCFC and the
 *               CMOS through 0x70/0x71, as firmware does, with a Sleep
 *               between the index and the data: K1056)
 *   \_GPE._L0D  a level GPE method (GPE 0x0D, unused by QEMU): the
 *               storm switch-off through ACPICA's real dispatch (K1054)
 *   \_SB.KCPU   a processor's idle states for src/arch/x86_64/
 *               cpu_power_test.c: _OSC (keeps the capabilities it was
 *               given in OSCC) and a _CST as a Comet Lake laptop's
 *               firmware has it, plus an I/O-port entry and a hint no
 *               processor lists. _HID "KOV0007", NOT ACPI0007, so the boot
 *               leaves it alone (its states are never used unless a test
 *               says so). SETM/SETP change its _CST and _PPC and notify
 *               0x81/0x80, as a laptop's firmware does on a charger
 *               change (K258)
 *   \_SB.KCP2   only _PDC (keeps its capabilities in PDCC)
 *   \_SB.KCP3   an _OSC that answers "failed"
 *
 * The battery, adapter and lid read the EC's registers once the EC is
 * there (ECON), else the defaults below: so a test changes what they
 * report by writing the simulated EC's registers, the way the real EC
 * would.
 *
 * Built with ACPICA's iasl (tools/acpi/make_ktest_ssdt.sh); the .aml
 * beside this file is the result, kept in git so the tests need no iasl.
 */
DefinitionBlock ("", "SSDT", 2, "KOVALN", "KTESTS", 0x00000001)
{
    /* GPE 0x0D's method (K1054): counts, nothing else. */
    Scope (\_GPE)
    {
        Method (_L0D, 0, NotSerialized)
        {
            \_SB.KTST.GPEC++
        }
    }

    Scope (\_SB)
    {
        Device (KEC0)
        {
            Name (_HID, "KOV0C09")
            Name (_UID, One)
            Name (ECON, Zero)
            Method (_REG, 2, NotSerialized)
            {
                If ((Arg0 == 0x03))
                {
                    ECON = Arg1
                }
            }

            OperationRegion (ERAM, EmbeddedControl, Zero, 0x0100)
            Field (ERAM, ByteAcc, NoLock, Preserve)
            {
                Offset (0x10),
                BSTS,   8,      /* battery state: 1 discharging, 2 charging */
                Offset (0x12),
                BRTE,   16,     /* present rate, mW */
                BREM,   16,     /* remaining capacity, mWh */
                BVLT,   16,     /* present voltage, mV */
                BFCC,   16,     /* last full charge capacity, mWh */
                ACIN,   8,      /* 1: on AC */
                LIDS,   8,      /* 1: lid open */
                BCYC,   16      /* cycle count */
            }

            Method (_Q50, 0, NotSerialized)
            {
                Notify (\_SB.KBAT, 0x80)
            }

            Method (_Q51, 0, NotSerialized)
            {
                Notify (\_SB.KAC0, 0x80)
            }

            Method (_Q52, 0, NotSerialized)
            {
                Notify (\_SB.KLID, 0x80)
            }
        }

        Device (KBAT)
        {
            Name (_HID, EisaId ("PNP0C0A"))
            Name (_UID, One)
            Name (_PCL, Package (0x01) { \_SB })
            Method (_STA, 0, NotSerialized)
            {
                Return (0x1F)
            }

            /* Full charge: from the EC, else 50000 mWh. */
            Method (FULL, 0, NotSerialized)
            {
                If (\_SB.KEC0.ECON)
                {
                    Return (\_SB.KEC0.BFCC)
                }

                Return (50000)
            }

            Name (PBIF, Package (0x0D)
            {
                Zero,           /* power unit: mW / mWh */
                60000,          /* design capacity */
                50000,          /* last full charge capacity (FULL) */
                One,            /* rechargeable */
                11400,          /* design voltage, mV */
                3000,           /* warning level */
                1500,           /* low level */
                100,
                100,
                "KTEST-BAT",
                "0001",
                "LION",
                "Kovalen"
            })
            Method (_BIF, 0, NotSerialized)
            {
                PBIF [0x02] = FULL ()
                Return (PBIF)
            }

            Name (PBIX, Package (0x15)
            {
                One,            /* revision */
                Zero,           /* power unit */
                60000,          /* design capacity */
                50000,          /* last full charge capacity (FULL) */
                One,            /* rechargeable */
                11400,          /* design voltage */
                3000,           /* warning */
                1500,           /* low */
                Zero,           /* cycle count (the EC's) */
                95000,          /* measurement accuracy, 1/1000 % */
                0xFFFFFFFF,
                0xFFFFFFFF,
                0xFFFFFFFF,
                0xFFFFFFFF,
                100,
                100,
                "KTEST-BAT",
                "0001",
                "LION",
                "Kovalen",
                Zero            /* swapping: none */
            })
            Method (_BIX, 0, NotSerialized)
            {
                PBIX [0x03] = FULL ()
                If (\_SB.KEC0.ECON)
                {
                    PBIX [0x08] = \_SB.KEC0.BCYC
                }
                Else
                {
                    PBIX [0x08] = Zero
                }

                Return (PBIX)
            }

            /* Discharging, 1500 mW, 40000 mWh, 11400 mV - or the EC's. */
            Name (PBST, Package (0x04) { One, 1500, 40000, 11400 })
            Method (_BST, 0, NotSerialized)
            {
                If (\_SB.KEC0.ECON)
                {
                    PBST [Zero] = \_SB.KEC0.BSTS
                    PBST [One] = \_SB.KEC0.BRTE
                    PBST [0x02] = \_SB.KEC0.BREM
                    PBST [0x03] = \_SB.KEC0.BVLT
                }
                Else
                {
                    PBST [Zero] = One
                    PBST [One] = 1500
                    PBST [0x02] = 40000
                    PBST [0x03] = 11400
                }

                Return (PBST)
            }
        }

        Device (KAC0)
        {
            Name (_HID, "ACPI0003")
            Name (_PCL, Package (0x01) { \_SB })
            Method (_PSR, 0, NotSerialized)
            {
                If (\_SB.KEC0.ECON)
                {
                    Return (\_SB.KEC0.ACIN)
                }

                Return (Zero)
            }
        }

        Device (KLID)
        {
            Name (_HID, EisaId ("PNP0C0D"))
            Method (_LID, 0, NotSerialized)
            {
                If (\_SB.KEC0.ECON)
                {
                    Return (\_SB.KEC0.LIDS)
                }

                Return (One)
            }
        }

        Device (KTS1)
        {
            Name (_HID, "INT3403")
            Name (_UID, One)
            Name (PTYP, 0x03)
            Name (_STR, Unicode ("Test CPU sensor"))
            Method (_STA, 0, NotSerialized)
            {
                Return (0x0F)
            }

            Method (_TMP, 0, NotSerialized)
            {
                If (\_SB.KTST.TFAL)
                {
                    Local1 = Zero
                    Local0 = (One / Local1)     /* fails: AE_AML_DIVIDE_BY_ZERO */
                    Return (Local0)
                }

                Return (\_SB.KTST.TMPV)
            }
        }

        Device (KTS2)
        {
            Name (_HID, "INT3403")
            Name (_UID, 0x02)
            Name (PTYP, 0x0B)
            Method (_STA, 0, NotSerialized)
            {
                Return (0x0F)
            }
        }

        Device (KGFX)
        {
            Name (_HID, "KOV0002")
            Device (KLCD)
            {
                Name (_ADR, 0x0400)
                Method (_BCL, 0, NotSerialized)
                {
                    Return (Package (0x0D)
                    {
                        80, 50, Zero, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100
                    })
                }

                Method (_BQC, 0, NotSerialized)
                {
                    Return (\_SB.KTST.BQCV)
                }
            }
        }

        Device (KCPU)
        {
            Name (_HID, "KOV0007")
            Name (_UID, One)
            Name (OSCC, Zero)
            Method (_OSC, 4, Serialized)
            {
                CreateDWordField (Arg3, Zero, STS0)
                CreateDWordField (Arg3, 0x04, CAP0)
                If ((Arg0 == ToUUID ("4077a616-290c-47be-9ebd-d87058713953")))
                {
                    OSCC = CAP0
                }
                Else
                {
                    STS0 |= 0x04    /* unknown UUID */
                }

                Return (Arg3)
            }

            /* K258: _CST answers by CSTM (0 the one below, as on the
             * charger; 1 on the battery: C1 and C6 only; 2 a broken one:
             * not a _CST package; 3 nothing usable). SETM sets it and
             * notifies 0x81 as firmware does on a charger change; SETP
             * sets _PPC and notifies 0x80. */
            Name (CSTM, Zero)
            Name (CSTX, 0x05)
            Name (PPCV, Zero)
            Method (_CST, 0, Serialized)
            {
                If ((CSTM == One))
                {
                    Return (CSTB)
                }

                If ((CSTM == 0x02))
                {
                    Return (CSTX)   /* an Integer: iasl checks only literals */
                }

                If ((CSTM == 0x03))
                {
                    Return (CSTC)
                }

                Return (CSTA)
            }

            Method (SETM, 1, Serialized)
            {
                CSTM = Arg0
                Notify (KCPU, 0x81)
            }

            Method (_PPC, 0, NotSerialized)
            {
                Return (PPCV)
            }

            Method (SETP, 1, Serialized)
            {
                PPCV = Arg0
                Notify (KCPU, 0x80)
            }

            Name (CSTB, Package (0x03)
            {
                0x02,
                Package (0x04)      /* C1: MWAIT 0x00 */
                {
                    ResourceTemplate ()
                    {
                        Register (FFixedHW, 0x01, 0x02, 0x0000000000000000, 0x01, )
                    },
                    One,
                    One,
                    1000
                },
                Package (0x04)      /* C6: MWAIT 0x20, a longer latency */
                {
                    ResourceTemplate ()
                    {
                        Register (FFixedHW, 0x01, 0x02, 0x0000000000000020, 0x03, )
                    },
                    0x02,
                    0xC8,
                    200
                }
            })
            Name (CSTC, Package (0x02)
            {
                One,
                Package (0x04)      /* an I/O-port C3 only: nothing usable */
                {
                    ResourceTemplate ()
                    {
                        Register (SystemIO, 0x08, 0x00, 0x0000000000001816, , )
                    },
                    0x03,
                    0xFD,
                    150
                }
            })
            Name (CSTA, Package (0x06)
            {
                0x05,
                Package (0x04)      /* C1: MWAIT 0x00 */
                {
                    ResourceTemplate ()
                    {
                        Register (FFixedHW, 0x01, 0x02, 0x0000000000000000, 0x01, )
                    },
                    One,
                    One,
                    1000
                },
                Package (0x04)      /* C6: MWAIT 0x20 */
                {
                    ResourceTemplate ()
                    {
                        Register (FFixedHW, 0x01, 0x02, 0x0000000000000020, 0x03, )
                    },
                    0x02,
                    0x97,
                    200
                },
                Package (0x04)      /* C10: MWAIT 0x60 */
                {
                    ResourceTemplate ()
                    {
                        Register (FFixedHW, 0x01, 0x02, 0x0000000000000060, 0x03, )
                    },
                    0x03,
                    0x0418,
                    100
                },
                Package (0x04)      /* an I/O-port C3: not used */
                {
                    ResourceTemplate ()
                    {
                        Register (SystemIO, 0x08, 0x00, 0x0000000000001816, , )
                    },
                    0x03,
                    0xFD,
                    150
                },
                Package (0x04)      /* MWAIT 0x52: no processor lists it */
                {
                    ResourceTemplate ()
                    {
                        Register (FFixedHW, 0x01, 0x02, 0x0000000000000052, 0x03, )
                    },
                    0x03,
                    0x0800,
                    50
                }
            })
        }

        Device (KCP2)
        {
            Name (_HID, "KOV0007")
            Name (_UID, 0x02)
            Name (PDCC, Zero)
            Method (_PDC, 1, Serialized)
            {
                CreateDWordField (Arg0, 0x08, CAPS)
                PDCC = CAPS
            }
        }

        Device (KCP3)
        {
            Name (_HID, "KOV0007")
            Name (_UID, 0x03)
            Method (_OSC, 4, Serialized)
            {
                CreateDWordField (Arg3, Zero, STS0)
                STS0 |= 0x02        /* "_OSC failure" */
                Return (Arg3)
            }
        }

        Device (KTST)
        {
            Name (_HID, "KOV0001")
            Name (TMPV, 0x0C3C)         /* KTS1's _TMP: 40.0 C, as the Legion's SEN1 */
            Name (TFAL, Zero)           /* 1: KTS1's _TMP fails */
            Name (BQCV, 70)             /* the backlight's level now */
            Name (ZTMP, 0x0C3C)         /* KTZ1's _TMP: 40.0 C until a test sets it */
            Name (PGST, One)            /* KPG0 is on (as firmware leaves a dGPU) */
            Name (PGON, Zero)           /* how often KPG0._ON ran */
            Name (PGOF, Zero)           /* how often KPG0._OFF ran */
            Method (SZTM, 1, NotSerialized)
            {
                ZTMP = Arg0
            }

            /* Arg0 rounds of a While loop: what the interpreter costs. */
            Method (LOOP, 1, NotSerialized)
            {
                Local0 = Zero
                While ((Local0 < Arg0))
                {
                    Local0++
                }

                Return (Local0)
            }
            Method (STMP, 2, NotSerialized)
            {
                TMPV = Arg0
                TFAL = Arg1
            }

            Method (NTFY, 2, NotSerialized)
            {
                If ((Arg0 == One))
                {
                    Notify (\_SB.KBAT, Arg1)
                }
                ElseIf ((Arg0 == 0x02))
                {
                    Notify (\_SB.KAC0, Arg1)
                }
                Else
                {
                    Notify (\_SB.KLID, Arg1)
                }
            }

            /* AML writing the EC: the lid register, through the region. */
            Method (WLID, 1, NotSerialized)
            {
                \_SB.KEC0.LIDS = Arg0
            }

            /* A dword of physical memory, read and written through a
             * SystemMemory region declared inside the method - as laptop
             * firmware's battery and thermal methods do: mapped at the
             * first access, unmapped when the method returns (K281). */
            Method (MRD4, 1, Serialized)
            {
                OperationRegion (MREG, SystemMemory, Arg0, 0x04)
                Field (MREG, DWordAcc, NoLock, Preserve)
                {
                    MVAL,   32
                }

                Return (MVAL)
            }

            Method (MWR4, 2, Serialized)
            {
                OperationRegion (MREG, SystemMemory, Arg0, 0x04)
                Field (MREG, DWordAcc, NoLock, Preserve)
                {
                    MVAL,   32
                }

                MVAL = Arg1
            }

            /* Busy for Arg0 ms (at most 4000, under the loop limit)
             * with Stall, which - unlike Sleep - never lets go of the
             * interpreter: firmware polling a dead device (K1053). */
            Method (HOLD, 1, NotSerialized)
            {
                Local0 = Timer
                While (((Timer - Local0) < (Arg0 * 0x2710)))
                {
                    Stall (0x64)
                }
            }

            Mutex (MUTX, 0x00)
            /* Hold MUTX for Arg0 ms, sleeping (Sleep lets go of the
             * interpreter, not of an AML mutex). */
            Method (HMTX, 1, NotSerialized)
            {
                Acquire (MUTX, 0xFFFF)
                Sleep (Arg0)
                Release (MUTX)
            }

            /* Acquire MUTX "forever": Zero if it was acquired (and is
             * given back at once), One if the wait was cut. */
            Method (AMTX, 0, NotSerialized)
            {
                If (Acquire (MUTX, 0xFFFF))
                {
                    Return (One)
                }

                Release (MUTX)
                Return (Zero)
            }

            Name (GPEC, Zero)           /* how often \_GPE._L0D ran */

            /* PCI configuration dword at CONFIG_ADDRESS Arg0, through
             * the port pair, as firmware does it - with a Sleep between
             * the address and the data, where the kernel may use the
             * pair itself (K1056). */
            OperationRegion (PCIO, SystemIO, 0x0CF8, 0x08)
            Field (PCIO, DWordAcc, NoLock, Preserve)
            {
                PADR,   32,
                PDAT,   32
            }

            Method (PCFR, 1, Serialized)
            {
                PADR = Arg0
                Sleep (0x02)
                Return (PDAT)
            }

            /* CMOS register Arg0 (bit 7 may be set) through 0x70/0x71. */
            OperationRegion (CMIO, SystemIO, 0x70, 0x02)
            Field (CMIO, ByteAcc, NoLock, Preserve)
            {
                CIDX,   8,
                CDAT,   8
            }

            Method (CMRD, 1, Serialized)
            {
                CIDX = Arg0
                Sleep (0x02)
                Return (CDAT)
            }

            Method (SPIN, 0, NotSerialized)
            {
                Local0 = Zero
                While (One)
                {
                    Local0++
                }

                Return (Local0)
            }
        }
    }

    Scope (\_SB)
    {
        /* The power resource of a root port's D3cold (_PR3). */
        PowerResource (KPG0, 0x00, 0x0000)
        {
            Method (_STA, 0, NotSerialized)
            {
                Return (\_SB.KTST.PGST)
            }

            Method (_ON, 0, NotSerialized)
            {
                \_SB.KTST.PGST = One
                \_SB.KTST.PGON++
            }

            Method (_OFF, 0, NotSerialized)
            {
                \_SB.KTST.PGST = Zero
                \_SB.KTST.PGOF++
            }
        }

        Device (KPEG)
        {
            Name (_HID, "KOV0003")
            Name (_PR0, Package (0x01) { \_SB.KPG0 })
            Name (_PR3, Package (0x01) { \_SB.KPG0 })
        }
    }

    Scope (\_TZ)
    {
        ThermalZone (KTZ1)
        {
            Method (_TMP, 0, NotSerialized)
            {
                Return (\_SB.KTST.ZTMP)
            }

            Method (_HOT, 0, NotSerialized)
            {
                Return (0x0E30)         /* 3632: 90.0 C */
            }

            Method (_CRT, 0, NotSerialized)
            {
                Return (0x0E62)         /* 3682: 95.0 C */
            }
        }

        ThermalZone (KTZ0)
        {
            Method (_TMP, 0, NotSerialized)
            {
                Return (0x0C6E)         /* 3182: 45.0 C */
            }

            Method (_CRT, 0, NotSerialized)
            {
                Return (0x0E94)         /* 3732: 100.0 C */
            }
        }
    }
}

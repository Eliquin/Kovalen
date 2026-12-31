# Sound: playing, the microphone and the Recorder

How Kovalen plays and records sound, who may record, and how a person
sees and stops it. The code: `src/drivers/audio/` (Intel HD Audio and the
mixer), `src/proc/syscall_audio.c` (SYS_AUDIO), `src/abi/audio.h` (the
contract, with every argument and error), `user/commands/audio.c`, the
desktop's indicator (`user/programs/desktop/micpill.c`), the question
window (`user/programs/portalk/micask.c`), Settings > Privacy & Security >
Microphone (`user/programs/settings/page_microphone.c`) and the Recorder
(`user/programs/recorder/`).

## 1. The microphone path

Intel HD Audio (HDA) codecs describe themselves as a graph of widgets.
At start the driver walks it for **inputs**: pin widgets that can take
input (pin capabilities, input bit), with a connection from an ADC (audio
input converter) through selectors and mixers. Each input is classed by
its pin configuration default: the **mic jack** (a headset or mic socket
with presence detection), the **built-in microphone** (an internal
analogue mic pin) and **line in**. The first present one in that order
records (`hda_find_inputs`, `hda_codec.c`). Digital pins (S/PDIF in) and
pins no ADC reaches are skipped.

Setting an input up (`hda_codec_setup_input`): the pin's input enabled
with the right bias (VREF 80% for a mic that wants it, 100% or 50% when
those are what it offers, none for line in), the input amplifiers and
the selector path unmuted at 0 dB (a boost of up to +20 dB for a mic
pin, where the pin has one), the ADC's converter set to 48 kHz 16-bit
stereo on its own stream tag. The controller's first input stream
(input streams come first in the stream descriptors) runs a buffer
descriptor list of 8 entries over a 64 KiB ring; the position is the
link position (LPIB) less the FIFO, as for playing.

**Robustness.** The capture pass runs on the mixer thread under the
audio lock (5 ms while recording). A stream that stops moving for
50 ms, or shows FIFO or descriptor errors, is shut off and restarted
once; a second failure within 10 s marks the microphone broken
(readers drain what was captured, then get `-EIO`). Jack presence is
looked at every 500 ms: plugging a headset moves recording to it, pulling
it moves back. Nothing waits on the hardware without a time-out.

**Built-in microphones that HDA can't reach.** On many laptops since
2019 - the Legion 5 15IMH6 among them, likely - the built-in microphones
are a **digital array** wired to the processor's audio DSP (Intel SST /
Sound Open Firmware), not to the HDA codec. ACPI's **NHLT** table lists
such arrays. `audio report` reads it and says so in its **Verdict** line:
that the built-in microphone is a digital array on the audio DSP, which
Kovalen does not drive (K660), and that a microphone in the headset jack
works. Kovalen has no DSP driver; the headset
jack (and a codec's own analogue mic, where there is one) is the target.

## 2. `audio report`

`sudo audio report` (root only: it reads every codec register it
prints) shows, for each codec: its vendor and device, every pin with
its configuration default (where, what, connection), its capabilities
(input, output, presence detection, VREF levels, amplifiers) and
whether something is plugged in; every ADC and the path from each input
pin to it; which input was chosen. Then the platform: the controller's
PCI id, whether a DSP is present (Intel SST/SOF class), NHLT's endpoints
(digital mic arrays and their microphone counts), and the **Verdict**:
which microphone records, or why none can. `audio report --json` gives
the same for a program. `audio` alone shows the state: whether there is
a microphone, its name, mute, the streams open and the apps allowed.

## 3. Who may record

Recording is gated per program and per account, by the person, in the
kernel (`src/drivers/audio/mic_access.c`):

- A program counts as a **subject**: `app:NAME` for an installed app's
  own image, `bin:NAME` for a program of the boot image, else
  `path:PATH`. A program an app starts (a tool in the home folder, say)
  is not that app: it counts as itself (`process->net_app_own`).
- **Root (uid 0) records without a question.** Root can read every
  recording on the disk anyway, so a question would protect nothing;
  **only the indicator shows it** - there is no prompt, no answer to
  remember, and Settings' list doesn't show root's programs. A **service
  account** (uid 1-999) never records: there is no person to ask.
- **Agents never record.** SYS_AUDIO is not in an agent's lot at all
  (docs/AGENTS.md); nothing grants it. (K661: a grant for a later agent
  feature would be the person's choice per agent, if ever wanted.)
- Anyone else: the first `AUDIO_CAPTURE_OPEN` is refused with `-EACCES`;
  the program then calls `AUDIO_MIC_ASK`. The desktop shows the system's
  question window (`portalk mic ID`, with the system mark; Allow is armed
  a second after it is really in front of the person, K486). **Allow** and
  **Don't allow** are remembered for that subject and account in the
  security store's `microphone` file, which no program - root's included
  - can write. Closing the window is "not now": nothing is remembered and
  the program waits 30 s before it may ask again, doubling to 32 minutes.
  A question nobody answers ends after 120 s; at most 8 wait at once.
- **No desktop to ask: refused at once** (K663, 30 December 2026). Only
  the session's desktop shows the question, and only to the person
  logged in there. With nobody logged in, in a text console session (no
  desktop), or for a program of another account than the person's,
  `AUDIO_MIC_ASK` says `-EHOSTDOWN` at once - no question waits 120 s for
  nobody, and no quiet time is earned - and `AUDIO_MIC_INFO`'s rule reads
  "not asked, and can't be: ..." with the reason. Root's programs still
  record without a question.
- **Fair between accounts, and no fresh prompts by copying.** An account
  has a budget: after 3 unanswered questions in a row (any programs - a
  copy of a program at a new path is a new subject but the same budget)
  none of its programs may ask for 30 s, doubling to 32 minutes; an
  answer starts it over. One account has at most 2 questions waiting and
  keeps at most 16 answers, so it can't fill the tables another account's
  person needs; its quiet times are kept per account, so cycling through
  subjects can't push anyone's wait out. The person's own changes (an
  answer in the window, a change in Settings) are written to the store at
  once, before the call returns (a safe save). A program denying itself
  is written at most once a second (a thread writes the latest table),
  however often it asks; a change that changes nothing is never written
  (K669).
- `AUDIO_MIC_ANSWER` is taken only from `/bin/portalk` of the boot image,
  started by the session's desktop, running as the person the question
  is for, not an agent - and only from **the** portalk the desktop named
  for that question (`AUDIO_MIC_SHOW`, the desktop's alone): no program
  allows itself, and another portalk can't answer for it. The window's
  headline names the subject the kernel verified, never the name a
  program was started under, the way the Applications list names it
  (`user/lib/app_catalog.c`, `app_names.c`; K670, the owner's option
  B): a system program by its title (`"Recorder" wants to use the
  microphone`), an installed app by the title in its app.conf - unless
  that title LOOKS like another name: compared by what the fonts draw
  (characters drawn as nothing dropped, spaces collapsed, case folded)
  with the built-in apps' titles and programs, the other installed
  apps' titles and installed names, the system's own programs in /bin
  and words like "kernel", "Kovalen" or "administrator". Then, as when
  its app.conf is missing or broken, by its installed name. app.conf
  refuses a title that is not UTF-8 or has an invisible character
  (`appconf_invisible`). The window's title says the same name
  (`Microphone - Recorder`). The line below always says which it is
  (`The installed app "recorder"`), and the answer is kept for the
  subject, never a title. Lookalike letters from other scripts are not
  caught yet (K730).
- Every refusal says which rule decided (`AUDIO_MIC_INFO.rule`), in words
  an app shows as they are.

**Seeing and stopping.** While anything records, the desktop shows the
**privacy island** (K1310, docs/NOTIFICATIONS.md; it was a pill at the
top of the screen until then): a red-edged island, always first in the
notifications' stack and drawn over every window, full screen too,
whatever Do Not Disturb or "show pop-ups" say, with no X and no timer -
a red dot, "Recorder is using the microphone" (the subject the kernel verified, named as the question
window names it, never the name the program was started under; or how
many apps), and **Stop**, which ends every listed
stream (`AUDIO_CAPTURE_STOP`; readers drain, then get `-ECANCELED`). **No
recording is too short to see:** the kernel keeps a program in the list
for 3 s after its streams end (`streams = 0`), longer than the desktop's
one-second look, and the island stays at least 3 s after the last look
that found anyone ("... used the microphone"). `AUDIO_MIC_INFO` also
counts the streams opened since boot and says when one was last open.
**Settings > Privacy & Security > Microphone** has the global mute (the
microphone records silence: programs keep running, nothing is heard) and
the list of apps that asked, with **Turn off** (remembered as denied; an
open stream ends at once) and **Forget** (asked again next time). The
page is the person's alone (KUI_PERSON_ONLY).

**The person's own.** Un-muting, **Forget** and **Turn off** for another
program are taken by the kernel only from Settings or portalk of the boot
image, started by the session's desktop, as the person logged in, not an
agent (`-EPERM` for any other program, root's included, and with nobody
logged in). A program of the person's account is not the person: if it
could un-mute or forget a "Don't allow", it could undo what the person
chose. Every un-mute, forget and turn-off is in the security log
(`microphone` events). Anyone may make things safer: mute, `audio stop
PID` (the volume rule), and a program may deny itself. `audio mute on`,
`audio apps` and `audio stop PID` work from the shell; `audio mute off`
and `audio deny|forget SUBJECT` are refused there and say to use
Settings.

## 4. Capture streams (the contract)

`AUDIO_CAPTURE_OPEN` gives a handle (a kernel object, read-only right)
for 16-bit samples, mono (the left and right averaged) or stereo, with a
buffer of 100 ms to 2 s (1 s by default) at the stream's rate. The rate
is 48 kHz (`rate` 0, the microphone's own) or any from 8000 to 48000
frames a second (K662): the pump then runs the stream's own **resampler**
(`resample.c`). Going down in rate, what lies above the new rate's half
must go first or it folds back as a false tone (a 12 kHz whistle
recorded at 16 kHz would come out at 4 kHz), so this is not the mixer's
straight line but a band-limited interpolation: a Kaiser-windowed sinc
(16 zero crossings each side, beta 6, cutoff 0.9 of the new half; the
table is worked out by `tools/make_resample_table.py` and committed as
whole numbers, since the kernel has no FPU). It passes the band flat
(a 6 kHz tone at 16 kHz keeps its level), stops what would fold back by
more than 60 dB (a 12 kHz tone at 16 kHz comes out at 1/16000 of its
level), keeps a constant level exactly and the frame count exact (no
drift). It looks ahead `half` input frames, so a resampled stream is
0.4 ms (44.1 kHz) to 2.3 ms (8 kHz) behind a 48 kHz one. **Cost**,
measured on the build host: a second of stereo takes 4.1 ms to 8 kHz,
4.2 ms to 16 kHz and 4.6 ms to 44.1 kHz (under 0.5 % of a core per
stream; 48 kHz streams take no resampler and cost what they did); the
KTEST `resampler_cost_is_small` prints the figures inside Kovalen. `AUDIO_CAPTURE_READ` takes whole
frames, waiting with `AUDIO_READ_WAIT`; what the program doesn't read in
time is counted as lost, never blocks the hardware. `AUDIO_CAPTURE_STATUS`
gives the counts and the **peak** of the last ~50 ms (a level meter
without reading the samples twice). Limits: 8 streams in all, 2 per
program (`-ENFILE`, `-EMFILE`); a stream the person stopped no longer
counts (its handle only reads what was captured). A program that dies
or closes its handle ends its stream; the input stops when the last one
goes. A waiting read never waits for frames that can't come: it looks
every second, and if the input is gone (the device shut off) or nothing
was pumped for 3 s while recording, the input counts as failed
(restarted once, then `-EIO` to every reader). The app interface
(src/abi/interface/v1.lock) is appended to, not changed:
`AUDIO_OP_COUNT` stays 15 for old programs, `AUDIO_OP_END` is 29.

New kernel surface (for review): SYS_AUDIO ops 15-28 (argument checks in
`syscall_audio.c`), the capture object and its rings (`capture.c`), the
permission store's parser (`mic_access.c`, fuzzed by
`mic_store_refuses_every_damaged_file`), NHLT parsing (`hda_report.c`,
bounded by the table's own length) and the input half of the HDA driver.

## 5. The Recorder

`recorder` (Start menu: Recorder) is a small sound recorder in the
manner of Windows 11's: record, pause, stop with a live level meter and
the time; the recordings listed newest first (from `~/Recordings`, made
when missing) with their lengths; play with a position slider; rename,
delete (asks first), Save as (the system file chooser; the file is put
in place only when written whole, a copy of the file byte for byte),
Open (PCM WAV of 8, 16, 24 or 32 bits, IEEE floating-point WAV of 32 or
64 bits, WAVE_FORMAT_EXTENSIBLE with either, mono or stereo, 8-48 kHz -
and 88.2, 96, 176.4 or 192 kHz files, played at a half or a quarter of
their rate, below). Recordings are 48 kHz 16-bit mono WAV, saved with
a safe save (docs/SAFE_SAVING.md) as "Recording N". A file is
played from the disk as it plays, a block at a time, never read whole.

- **Long recordings (K665).** A take goes to the disk as it is made, at
  most 12 hours (what a WAV file's 32-bit sizes can say): into the safe
  save's temporary file next to "Recording N.wav", its header given the
  sizes so far and the file synced every 10 seconds. Stop cuts it to
  whole frames, writes the final sizes, syncs and renames it; a failure
  there keeps the file (chosen, playable, Save as works) and says so. A
  full disk stops the take and keeps what was written whole, with a
  message. A crash or power cut leaves the temporary file playable up
  to its last sync; the next start finishes such a file - only when its
  Recorder is no longer running and its header is the Recorder's own -
  as "Recording N" (or "Recording N (recovered)" if the name was taken)
  and says so; one shorter than a header is deleted, anything else is
  left alone. Record with nothing recorded leaves no file. Without a
  recordings folder the take goes to /tmp and waits for Save as (/tmp
  is not kept over a restart).

- **Permission.** The first Record asks; the window says "Waiting for
  your answer" until the person answers in the system's window, then
  records. A refusal shows the kernel's rule and where to change it.
- **Stopped from outside.** Stop on the indicator, Turn off in Settings
  or a failing microphone end the recording; what was recorded is kept
  and saved, and the window says why.
- **Agents.** Every control is named and the state is in the meaning
  tree (status, time, position). An agent may play, pause, open and list;
  Record, Rename and Delete are the person's (KUI_PERSON_ONLY), and the
  kernel refuses an agent the microphone in any case.
- **The WAV reader** (`user/lib/wav.c`, `wav.h`; K666) is shared by
  the Recorder and Music. The format chunk's reader is one for both:
  tags 1 (PCM), 3 (IEEE float) and 0xFFFE (WAVE_FORMAT_EXTENSIBLE, its
  whole sub-format GUID checked), the container width from the block
  size, the valid bits no wider than it, at most 8 channels and 4-192
  kHz; and so is the sample reader (every format to Q23, floats clipped
  at four times full scale, NaN as silence). The Recorder's walk over
  the chunks is strict (RIFF sizes checked against the file, chunks
  bounded, one `fmt ` before `data`, block size and byte rate must agree,
  the header within 64 KiB); Music's stays lenient and streaming, as a
  player's should. It has a host test (`tests/host/wav_test.c`) and a
  fuzzer (`tools/fuzz/wav`). Refusals say why in words: "only mono and
  stereo files play here", "the sound is compressed (only PCM and
  floating-point WAV play)", or the rates that play.
- **Playing 96 kHz files.** The sound path takes 8-48 kHz (abi/audio.h),
  so a faster file is played at a half (88.2 and 96 kHz, any even rate
  up to 96 kHz) or a quarter (176.4 and 192 kHz, any rate up to 192 kHz
  divisible by 4); other rates above 48 kHz are refused with the rates
  that play. Dropping samples alone would fold everything above 24 kHz
  back into the hearing range, so each output sample is a windowed-sinc
  low-pass first (`wav_decimate`): Kaiser window, beta 7.86, 63 taps for
  a half and 127 for a quarter, coefficients in Q30 (the tables in
  wav.c). Flat to 0.001 dB up to 20 kHz, at least 80 dB down from 28 kHz
  (for 96 kHz; the host test measures both on sines). The filter has no
  memory between blocks - each output sample reads only the input around
  it - so seeking is exact and a block costs a read of 63 extra frames.
  The rest of the file's quality is kept: Save as copies it unchanged.
- **Tests.** `recorder --selftest` runs everything with a fake
  microphone and speaker on the real file system, plus the golden
  pictures (dark, light, 150%, high contrast, recording); the KTEST
  `the_recorder_passes_its_selftest` runs it.

## 6. Testing with sound in QEMU

`tests/run-tests.sh` feeds QEMU's HDA microphone a 1 kHz tone when it
can: QEMU's ALSA back end reads an ALSA "file" PCM whose input is a FIFO
written by `tests/mic-tone.py` (no sound hardware or server on the host).
The KTEST `microphone_records_the_tone_fed_to_qemu` records half a second
and counts the zero crossings (900-1100 a second) and the peak. Without
ALSA on the host the test says so and passes; the rest of the capture
tests use the driver's test hooks.

## 7. The headphone jack

Every 500 ms the codec is asked whether headphones are plugged in; while
they are, the speakers are switched off. A codec answers in microseconds,
but a slow or dying one takes up to its time limit per command (20 ms,
two commands per headphone jack). Since K1193 a thread of its own, "audio
jack", asks - without the audio lock: it notes the output device and a
generation under the lock, lets it go, asks (the driver's codec commands
have a lock of their own, `verb_lock` in `hda.c`), and takes the lock again
only to switch the speakers, if the device and the generation are still
the same (a device switched or restarted meanwhile: the answer is dropped
and asked again next time). So the mixer thread sends no codec command in
its steady state, and a slow codec never holds up the mixing or a
program's sound. Test: `a_slow_headphone_jack_answer_does_not_hold_the_mixer`
(an 800 ms answer: the lock stays free, the mixer keeps its passes).

The microphone jack, looked at only while recording, is asked by the same
thread the same way (K1301): `capture_jack_watch_locked` notes whether the
input records and a count of its starts and stops, `capture_jack_sense`
asks without the lock, and `capture_jack_apply_locked` restarts the input
on the other source if the answer changed - unless it stopped or
restarted meanwhile. Test: `a_slow_microphone_jack_answer_does_not_hold_the_mixer`.
So the mixer thread sends no codec command at all while it runs, and its
passes never wait behind a slow jack answer on `verb_lock` either.

What still sends codec commands under the audio lock: a stream's start
and stop (the input's path set-up) and a volume change. One of those may
now wait behind the jack thread's command in flight - one command at
most: the mutex hands `verb_lock` to a waiter at the jack thread's next
release, and a codec answers its commands in order anyway (K1302).
`verb_lock` itself is tested by `codec_commands_from_several_threads_take_turns`
(three threads, every command made slow: never two inside the driver at
once, every answer right).

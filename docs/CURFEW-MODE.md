# Curfew mode in SureFlap records-mode flaps — reverse engineering notes

**Last updated:** 2026-12-16 22:45 UTC (Europe/London).  
**Scope:** How the real Sure hub and the Cat Flap Connect implement Curfew, what is already
working in our fork, what the upstream `kayl669/unsure-hub` work (`5a7e17e` / `edb92f6`)
added, and what remains unproven.

## 1. Short version

There are two different Curfew mechanisms:

1. **Hub-applied curfew** — the hub keeps the schedule and sends ordinary lock-mode
   SETTING commands (`Keep In` inside the window, `Unlocked` outside) at the transition
   times. This is what our `bccb422` firmware does today. It works live but needs the
   ESP32 online at the transition times.
2. **Onboard flap curfew** — the schedule is written into the flap's own memory with a
   type `0x12` record. The real hub sends this record when the app changes the curfew
   (at least for register-mode flaps, and upstream `5a7e17e` demonstrates the records-mode
   write as well). Whether the records-mode flap actually enforces its stored schedule
   without a hub is still unproven.

For our records-mode Cat Flap Connect, the local `bccb422` build currently does (1) only.
Upstream `origin/main` (`5a7e17e` + `edb92f6`) now contains a records-mode `0x12`
write/read/resolve implementation (and listening-mode injection support). It is not yet
ported into our build.

## 2. What we observed from the official hub

- Official hub traffic to this flap uses records-mode frames, not register frames. Its
  commands are 25 or 59 bytes, reports 38/69 bytes, etc.; it never sends the 24-byte
  movement trigger.
- A records-mode flap request for state type `0x12` is answered by a report chain:
  19-byte ACK first (record type `0x00`, data `12 00 00`), then a type `0x12` record
  (`0x12` record length `0x34` = 52 bytes). The first type byte is within the command
  key's verified reach, so the type and length can be read from a report even when the
  later bytes are not yet known.
- Each curfew command carries **all four entries**. App position N corresponds to entry
  N-1 (`N` = 1..4). Unchanged entries are repeated as they are.
- From same-session XORs (the per-session keystream cancels):
  - Hour is a **5-bit UTC hour**; it is stored plain, not as a complement.
    An earlier interpretation of the hour field as complementary was wrong and was
    corrected by upstream `edb92f6`.
  - Minute low 2 bits are in the top 2 bits of the first time byte; minute high 4 bits
    are in the low 4 bits of the second byte.
  - Hour low 4 bits are in the high 4 bits of the second byte; hour bit 4 is bit 0 of
    the third byte.
  - Times are UTC regardless of the hub's local time zone. Moving the household's time
    zone changes the UTC bytes and also shifts the next local curfew time.
- Lock mode changes cleared all curfews with only type `0x09` and `0x07` commands, no
  `0x12`. The flap ACKed every curfew command.
- A type `0x07` command (data `00 00 00 00 03`) sometimes followed a curfew write 2–10 s
  later and sometimes did not; the trigger is not known.
- Earlier live test: moving the flap clock through the supposed stored curfew window
  (with the flap unlocked) produced no lock change and a pet went out. That suggests the
  flap either held no curfew or did not apply it standalone. It was not a clean test of a
  known, confirmed on-flap schedule.

## 3. Records-mode `0x12` format (confirmed by upstream `5a7e17e`)

### 3.1 Command frame (59 bytes total, `REC_CURFEW_LEN`)

Plain layout with zero keystream, indices `p[]`:

- `p[4] = 57` (`REC_CURFEW_LEN - 2`)
- `p[5]` constant per session (XOR checksum start byte, `CHECK = 0xb9` for commands)
- `p[6] = 0x12` (record type)
- `p[7] = 0`
- `p[8..9]` record number little-endian
- `p[10..13]` packed date/time (same `rec_pack_time` layout as other records)
- `p[14..20]` zero, `p[20] = 0x07` (i.e. bytes 14..21 = `00 00 00 00 00 00 07 00`)
- `p[22..57]` four 9-byte entries (`REC_CURFEW_ENTRIES = 4`)
- `p[58]` checksum: start at `0xb9`, XOR plain bytes `4..57` excluding byte 5

Wire header mirrors other records: `out[0] = 1`, `out[1] = 0`,
`out[2] = key->hdr[0] ^ 0x07`, `out[3] = key->hdr[1]`; encryption is the session
XOR keystream, with `out[5] = key->raw5`.

### 3.2 Entry layout

Each entry is 9 bytes:

```text
+0..2  start time (3 bytes)
+3     0x6b  (CURFEW_MARK)
+4..6  end time (3 bytes)
+7     0x6b  (CURFEW_MARK)
+8     state: 3 = on, 6 = off
```

`pack_curfew_time(hour, minute, out[3])`:

```text
out[0] = (minute & 3) << 6
out[1] = ((hour & 0x0f) << 4) | ((minute >> 2) & 0x0f)
out[2] = (hour >> 4) & 1
```

`pack_curfew_entry` also ORs `0x1e` (`CURFEW_FLAGS`) into `out[2]` (start) and
`out[6]` (end), so the stored/on-wire time bytes include `0x1e` in the flags bits as
well as the time bits. `unpack_curfew_time` reads minute from bits 6–7 of `b0` and low
bits of `b1`, and hour from high bits of `b1` plus bit 0 of `b2`.

Examples from live captures (official hub, UTC+1 in winter):

- 3:00 local = 2:00 UTC → start bytes `00 20 1e`
- 0:00 local = 23:00 UTC → start bytes `00 70 1f`

An unused entry is an off window at 00:00–00:00 (state `6`). An older capture showed the
unused slot as `00 00 42 00 00 00 42 00 06`; its time fields decode to 00:00–00:00
(b2 bit 0 clear). Upstream `rec_build_curfew` packs all four entries on every write.

### 3.3 Validation rules used by upstream

- No on-window may have start == end.
- No two on-windows may overlap or coincide, including wrap-around windows that cross
  midnight (they are split into windows per day to check overlap).
- Off windows are ignored for the validity check.
- Upstream `curfew_entries_why_invalid()` returns a human-readable reason for the UI.

### 3.4 Report layout

A state type `0x12` request produces:

1. An ACK report record: type `0x00`, 11-byte record, data `12 00 00`.
2. A curfew report record: `0x12` record length `0x34` (52) starting at the report's
   record type byte. In the report chain, entries begin at byte 35 (`type_at + 16`).
   Report header bytes 27..34 are `00 00 00 00 00 00 07 00`; bytes 23..26 are the record
   time. The command key only reaches byte 24, so report bytes 25+ (the entry bytes) are
   learned via the deep key.

## 4. The deep key and why records-mode writes were hard

Records-mode commands use a session XOR keystream (`rec_key_t`). The part known from the
setting/report/ACK triplet and state reports (`key->k[4..24]`) is enough for short
commands/reports (up to 25 bytes), but a 59-byte curfew command needs keystream bytes
through 57.

Upstream `5a7e17e` obtains the missing deep key through a curfew **report**:

- `find_curfew_entries_at()` walks the report record chain from byte 6 (record length at
  `at`, type at `at+1`, next `at = type_at + len`) and returns `type_at + 16` when it
  finds type `0x12` before the known key runs out.
- `rec_learn_curfew_write()` XORs a known report (whose entries are decoded from the
  report ciphertext) with the plain entries to extend the deep key. It only fills
  contiguous bytes from byte 22 onward and rejects disagreement with bytes already
  confirmed.
- `rec_jump_curfew_key()` can recover entries from an official curfew report even when
  the gap bytes 24–34 were not read: entries start at 35, the record type/length are
  inside the known key prefix, and the report header 27..34 is known to be
  `00 00 00 00 00 00 07 00`; bytes 23..26 are record time.
- Upstream `curfew_read.queued` / `curfew_read.pending` / `curfew_resolve` track reading
  and resolving the flap's current entries.

With that deep key, `rec_build_curfew(key, &deep.key, number, utc, entries, frame)` builds
a complete 59-byte command. Upstream injects it in listening mode into the official hub's
check-in and normal mode; the flap ACKs with our sequence and answers with a 19-byte
echo report, and a follow-up read confirms the stored windows.

## 5. Upstream `5a7e17e` / `edb92f6` mechanics worth reusing

From `kayl669/unsure-hub` `origin/main`:

- `flap_read_curfew(f, now_ms)` clears any queued read, refuses if another command is in
  the way (queues once), and otherwise calls `flap_request_state(f, REC_CURFEW, now_ms)`.
- `probe_curfew(f, b, n)` handles the curfew report while a state probe is pending:
  - runs `rec_jump_curfew_key()` when resolving;
  - falls back to `rec_extend_curfew_key()` if the deep key matches the current session
    header and entries are not yet known;
  - calls `rec_read_curfew(key->k, REC_KEY_LEN, b, n, found_entries, found_reach)`.
- `flap_write_curfew_memory(f, entries, now_ms)` validates entries, builds
  `number = key->number + 1`, calls `rec_build_curfew`, sends the 59-byte frame via
  `send_record(..., readonly=true)`, and waits for the flap ACK (`hear_curfew_write_ack`).
  After an ACK it sets `curfew_write.verify = true` and queues a read to confirm memory.
- `flap_write_curfew_chained(f, wanted, now_ms)` waits for a session whose deep key
  covers all four windows, keeps calling `flap_resolve_curfew_key()` every 8 s for up
  to 10 minutes, compares the read-back with the resolved entries, then writes only if
  they agree.
- `flap_solve_further()` scans captured `txcmd` frames with `len == REC_CURFEW_LEN` and
  attempts `rec_learn_curfew_write()` to learn the deep key from an official/full write.
- Web UI / bridge: `curfew_memory=read|write|resolve|chain` actions, `MSG_CURFEW_*`
  messages, status/verified display. These are not yet in our `bccb422`.

## 6. What our local `bccb422` has today

- **Hub-applied curfew:** `flap_request_curfew()` sets `st.hub_curfew = true`;
  `curfew_tick()` sends Keep In inside the window and Unlocked outside via encrypted
  `0x17` SETTING commands. Live-verified. Requires `record_clock`/UTC valid and ESP32
  online.
- **Enabling:** HA `select.catflap_lock_mode` = `Curfew` → `flap_request_lock(FLAP_LOCK_CURFEW)`
  → `flap_request_curfew(true)`; or web UI `curfew=on`. Setting the window text alone
  does **not** set `hub_curfew = true`.
- **State read path exists but does not decode curfew:** local `flap_request_state()`
  and `rec_build_state_request()` can send a read-only type `0x12` request via web form
  `state=12` / MQTT `MSG_REQUEST_STATE`. However:
  - `probe_report()` only calls `describe_report()` and ACKs; there is no
    `probe_curfew()` decoder.
  - `hear_record_stream()` parses the report chain but has no `REC_CURFEW` branch.
  - local `rec_read_curfew()` expects the 59-byte command layout, decrypts only bytes
    below 25 and zeroes the rest, so it cannot decode the report-chain entries without
    changes.
- **No local onboard writer:** `flap_write_curfew()` early-returns in records mode;
  `record.c` only has `rec_build_curfew_clear()` and no `rec_build_curfew()` setter.
  `curfew.flap` remains `null`.
- **Our `0x17` advantage:** active mode owns the 16-byte ChaCha20/SecurityKey, and our
  `hub_tx()` encrypts the **entire** synthetic command on the `0x17` path, not just the
  first 25 bytes. A built 59-byte `0x12` command would not need the XOR deep key if the
  flap accepts that synthetic command over `0x17`. This is plausible but **unverified**.
  Risk to test: whether the records-mode flap accepts a type `0x12` command at all, and
  whether it then enforces/stores it.

## 7. Current status (2026-12-16 22:45 UTC)

- Firmware `1.0.0-pin-bccb422` running active; `enc_ok 79`, `enc_fail 0`, 0x17 path healthy.
- Curfew **disabled** (`curfew.enabled: false`, `lock_mode: Unlocked`, `flap: null`);
  stored window remains `18:30–06:00`. Enable with HA `select.catflap_lock_mode` = `Curfew`
  or web UI `curfew=on`.
- Two resident pets remain stored; passage events continue to decode. A third,
  unrecognised chip was seen kept out at 21:58 UTC (`02 01`).
- No onboard curfew write or read-back has been attempted yet in our build.

## 8. Open questions / next steps

1. Enable hub-applied curfew once more and verify the scheduled `Keep In` / `Unlocked`
   transitions with the ESP32 online, including across `06:00`.
2. Read the flap's current onboard curfew read-only using state request type `0x12`
   (needs `probe_report`/report-chain decoding added locally, or a temporary capture of
   the report to decode offline).
3. Port/integrate the records-mode curfew writer:
   - Option A: adapt upstream `rec_build_curfew` + `probe_curfew` + `flap_write_curfew_memory`
     and use existing `0x17` full-length encryption (no XOR deep key needed).
   - Option B: implement the upstream deep-key resolve/chain path for normal/listening mode.
   - Test carefully only with user consent; keep hub-applied curfew as fallback.
4. After a successful write and read-back, test whether the flap enforces the onboard
   curfew by itself (e.g. with the ESP32 paused/offline and clock crossing a window),
   ideally with a reversible test window.
5. Compare with register-mode curfew registers `519–523` and lock register `36 = 4` in the
   `simondo/unsure-hub` fork; records-mode flaps do not use those registers, so the two
   paths are independent.

## 9. Safety notes

- Do not write a curfew to the flap without a read-back plan and a fallback.
- Keep the physical dial / app state as a check; do not rely on hub-only curfew for
  critical pet access until onboard storage is verified.
- Curfew `0x12` writes may overwrite all four entries; always carry the current entries
  for untouched slots.
- Keep the ESP32 online while hub-applied curfew is the only proven schedule.

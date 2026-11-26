# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Meeting recording path and the project device.guide assembly.

The meeting writer runs on a task with an internal stack while capture
runs on the voice task (PSRAM stack), so the two halves cannot be linked
into one host harness without re-creating most of FreeRTOS + FAT. What
can be pinned on the host, and is pinned here:

* the WAV contract itself -- the header byte array baked into
  muse_meeting.c is decoded and checked against the IMA-ADPCM format
  the header file promises, field by field;
* the arithmetic of the space gate (reserve + minimum-free blocks) and
  of the fact sample count in muse_voice.c's meeting_session();
* the ordering invariants the two reviews (P2, weekend) established:
  the dump guard is armed before the writer creates the file, s_op_err
  is reset only by the writer at BEGIN, a failed save is never reported
  as a success, and an error-path tail is dropped rather than padded;
* the init retry contract: a first setup that fails under boot-time
  memory pressure re-arms instead of latching its error for the whole
  boot, and a partial setup is undone before any retry;
* the device.guide assembly the firmware build performs for this
  project's custom guide, run for real through cmake in script mode,
  including its failure modes (missing / empty / oversize /
  unterminated-comment guides are refused).
"""

from __future__ import annotations

import hashlib
import re
import shutil
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MEETING_C = (ROOT / "components/muse/muse_meeting.c").read_text()
MEETING_H = (ROOT / "components/muse/muse_meeting.h").read_text()
VOICE_C = (ROOT / "components/muse/muse_voice.c").read_text()
INPUT_C = (ROOT / "components/muse/muse_input.c").read_text()
LANG_ZH_C = (ROOT / "components/muse/muse_lang_zh.c").read_text()
OVERLAY = (ROOT / "devices/sdkconfig.muse-gadget-v1").read_text()

# The assembled project guide is a frozen part of the Monday candidate:
# pinning its exact bytes makes any accidental guide drift a test
# failure instead of a silent firmware change. An intentional guide
# edit updates these two constants in the same commit.
GUIDE_ASSEMBLED_BYTES = 2041
GUIDE_ASSEMBLED_SHA256 = "efced10c5d5543db48fbdbba6c1428cc6258602dcfd191583e9d7c49b00f95b2"


def segment(source: str, start: str, end: str) -> str:
    """Source text from one top-level marker up to (not incl.) the next."""
    i = source.index(start)
    return source[i:source.index(end, i)]


def define_int(source: str, name: str) -> int:
    match = re.search(rf"#define {name}\s+\(?([0-9]+)(?:\s*\*\s*([0-9]+))?", source)
    if not match:
        raise AssertionError(f"define not found: {name}")
    value = int(match.group(1))
    if match.group(2):
        value *= int(match.group(2))
    return value


def wav_header_bytes() -> bytes:
    body = segment(MEETING_C, "static const uint8_t WAV_HDR", "#define HDR_OFF_RIFF_SIZE")
    body = re.sub(r"/\*.*?\*/", "", body, flags=re.S)
    inner = body[body.index("{") + 1:body.rindex("}")]
    values = []
    for token in inner.split(","):
        token = token.strip()
        if not token:
            continue
        if token.startswith("'"):
            values.append(ord(token[1]))
        else:
            values.append(int(token, 0))
    return bytes(values)


WRITER = segment(MEETING_C, "static void writer_task(", "\nstatic esp_err_t setup(")
INIT_ONCE = segment(MEETING_C, "static esp_err_t init_once(void)", "\n/* Raw mount;")
LOCK_INIT = segment(MEETING_C, "static esp_err_t lock_init_once(void)", "\nstatic void setup_undo(")
SETUP_UNDO = segment(MEETING_C, "static void setup_undo(", "\nstatic esp_err_t setup(void)")
SETUP = segment(MEETING_C, "static esp_err_t setup(void)", "\n/* setup() to success,")
BEGIN = segment(MEETING_C, "esp_err_t muse_meeting_begin(", "\nbool muse_meeting_write(")
WRITE = segment(MEETING_C, "bool muse_meeting_write(", "\nesp_err_t muse_meeting_end(")
END = segment(MEETING_C, "esp_err_t muse_meeting_end(", "\nvoid muse_meeting_console_list(")
SESSION = segment(VOICE_C, "static esp_err_t meeting_session(void)", "\nstatic void voice_task(")
START_FAILED = segment(VOICE_C, "static void meeting_start_failed(", "\n/* One 512-byte")
SALVAGE_ONE = segment(MEETING_C, "static void salvage_one(", "\n/* Caller holds s_lock")
SALVAGE_ALL = segment(MEETING_C, "static void salvage_orphans(void)",
                      "\n/*\n * Boot-time mount,")
MOUNT_FN = segment(MEETING_C, "esp_err_t muse_meeting_mount(void)",
                   "\nbool muse_meeting_mounted(")


class WavContractTest(unittest.TestCase):
    def test_header_constants_agree_with_the_public_header(self):
        self.assertEqual(define_int(MEETING_H, "MUSE_MEETING_BLOCK_BYTES"), 512)
        self.assertEqual(define_int(MEETING_H, "MUSE_MEETING_BLOCK_SAMPLES"), 1017)
        self.assertEqual(define_int(MEETING_H, "MUSE_MEETING_RATE"), 16000)

    def test_header_is_sixty_bytes_and_well_formed(self):
        hdr = wav_header_bytes()
        self.assertEqual(len(hdr), define_int(MEETING_C, "MEET_HDR_BYTES"))
        self.assertEqual(len(hdr), 60)
        self.assertEqual(hdr[0:4], b"RIFF")
        self.assertEqual(hdr[8:12], b"WAVE")
        self.assertEqual(hdr[12:16], b"fmt ")
        self.assertEqual(struct.unpack_from("<I", hdr, 16)[0], 20)  # fmt size

    def test_header_fields_match_ima_adpcm_at_the_promised_rate(self):
        hdr = wav_header_bytes()
        rate = define_int(MEETING_H, "MUSE_MEETING_RATE")
        block = define_int(MEETING_H, "MUSE_MEETING_BLOCK_BYTES")
        samples = define_int(MEETING_H, "MUSE_MEETING_BLOCK_SAMPLES")
        self.assertEqual(struct.unpack_from("<H", hdr, 20)[0], 0x11)  # IMA-ADPCM
        self.assertEqual(struct.unpack_from("<H", hdr, 22)[0], 1)     # mono
        self.assertEqual(struct.unpack_from("<I", hdr, 24)[0], rate)
        self.assertEqual(struct.unpack_from("<I", hdr, 28)[0], rate * block // samples)
        self.assertEqual(struct.unpack_from("<H", hdr, 32)[0], block)
        self.assertEqual(struct.unpack_from("<H", hdr, 34)[0], 4)     # bits/sample
        self.assertEqual(struct.unpack_from("<H", hdr, 36)[0], 2)     # cbSize
        self.assertEqual(struct.unpack_from("<H", hdr, 38)[0], samples)

    def test_patch_offsets_point_at_the_fields_they_patch(self):
        hdr = wav_header_bytes()
        self.assertEqual(hdr[40:44], b"fact")
        self.assertEqual(struct.unpack_from("<I", hdr, 44)[0], 4)     # fact size
        self.assertEqual(hdr[52:56], b"data")
        self.assertEqual(define_int(MEETING_C, "HDR_OFF_RIFF_SIZE"), 4)
        self.assertEqual(define_int(MEETING_C, "HDR_OFF_FACT_SAMPLES"), 48)
        self.assertEqual(define_int(MEETING_C, "HDR_OFF_DATA_SIZE"), 56)
        # Each offset lands inside its chunk, not on a neighbouring field.
        self.assertEqual(40 + 8, define_int(MEETING_C, "HDR_OFF_FACT_SAMPLES"))
        self.assertEqual(52 + 4, define_int(MEETING_C, "HDR_OFF_DATA_SIZE"))

    def test_block_encoding_seeds_each_block_with_its_first_sample(self):
        encode = segment(VOICE_C, "static void meet_encode_block(", "\nstatic esp_err_t meeting_session(")
        self.assertIn("out[0] = (uint8_t)(pcm[0] & 0xff)", encode)
        self.assertIn(".pred = pcm[0], .index = 0", encode)
        self.assertIn("MUSE_MEETING_BLOCK_SAMPLES - 1", encode)
        self.assertIn("out + 4", encode)  # nibbles follow the 4-byte preamble


class SpaceGateTest(unittest.TestCase):
    def test_minimum_free_space_is_about_one_minute(self):
        blocks = define_int(MEETING_C, "MEET_MIN_FREE_BLOCKS")
        byte_rate = 16000 * 512 // 1017
        seconds = blocks * 512 / byte_rate
        self.assertGreaterEqual(seconds, 55)
        self.assertLessEqual(seconds, 65)

    def test_begin_refuses_below_reserve_plus_minimum(self):
        self.assertIn("free_bytes < MEET_RESERVE_BYTES + MEET_MIN_FREE_BLOCKS"
                      " * MUSE_MEETING_BLOCK_BYTES", BEGIN)
        # The refusal is a full disk, and says so with its own code:
        # it used to return ESP_ERR_NO_MEM, which the voice layer
        # could not tell from a memory failure or a dead store, so a
        # full disk reported as "storage unavailable".
        self.assertIn("return MUSE_MEETING_ERR_FULL", BEGIN)
        self.assertIn("#define MUSE_MEETING_ERR_FULL ESP_ERR_INVALID_SIZE", MEETING_H)
        self.assertEqual(define_int(MEETING_C, "MEET_RESERVE_BYTES"), 256 * 1024)

    def test_begin_reads_free_space_from_the_fat_driver(self):
        # POSIX statvfs() is an ENOSYS stub in ESP-IDF (esp_libc
        # syscalls.c, "TODO IDF-9879"): a begin() that asks it for the
        # free space fails on every call, so no recording could ever
        # start — which is exactly what it did until 2026-11-20, hidden
        # behind the writer-task allocation failure. The check must go
        # through the FAT driver's own esp_vfs_fat_info(), and the
        # query must run on the writer task (MSG_SPACE): f_getfree()
        # can flush a dirty FAT window — a flash write — and flash
        # writes must not run on the voice task's PSRAM stack.
        self.assertIn("esp_vfs_fat_info(MEET_BASE", WRITER)
        self.assertNotIn("esp_vfs_fat_info", BEGIN)
        self.assertIn("MSG_SPACE", BEGIN)
        self.assertNotIn("statvfs(MEET_BASE", BEGIN)
        self.assertNotIn("struct statvfs", BEGIN)

    def test_max_blocks_spends_everything_above_the_reserve(self):
        self.assertIn("*max_blocks = (uint32_t)((free_bytes - MEET_RESERVE_BYTES)"
                      " / MUSE_MEETING_BLOCK_BYTES)", BEGIN)

    def test_pool_holds_about_three_seconds_of_audio(self):
        pool = define_int(MEETING_C, "MEET_POOL_BLOCKS")
        seconds = pool * 1017 / 16000
        self.assertGreaterEqual(seconds, 2.5)
        self.assertLessEqual(seconds, 3.5)


class BeginPathTest(unittest.TestCase):
    def test_begin_never_formats(self):
        # begin() runs on the voice task; formatting there would crash it.
        # The only format path is the boot-time mount.
        self.assertIn("mount(false)", BEGIN)
        self.assertNotIn("mount(true)", BEGIN)
        self.assertNotIn("mount_or_format_once", BEGIN)
        mount_fn = segment(MEETING_C, "esp_err_t muse_meeting_mount(void)",
                           "\nbool muse_meeting_mounted(")
        self.assertIn("mount_or_format_once()", mount_fn)

    def test_next_name_is_the_first_gap_in_the_sequence(self):
        nxt = segment(MEETING_C, "static int next_index(void)",
                      "\nesp_err_t muse_meeting_begin(")
        self.assertIn('MEET_BASE "/MEET%04d.WAV"', nxt)
        self.assertIn("stat(path, &st) != 0", nxt)

    def test_dump_guard_is_armed_before_the_writer_is_told(self):
        armed = BEGIN.index("s_recording = true")
        sent = BEGIN.index("xQueueSend(s_wq, &m, portMAX_DELAY)")
        self.assertLess(armed, sent)
        self.assertIn("strlcpy(s_current, m.name", BEGIN[:sent])

    def test_stale_done_token_is_drained_before_sending(self):
        drain = BEGIN.index("while (xSemaphoreTake(s_done, 0) == pdTRUE)")
        sent = BEGIN.index("xQueueSend(s_wq, &m, portMAX_DELAY)")
        self.assertLess(drain, sent)

    def test_begin_timeout_resyncs_through_end(self):
        self.assertIn("muse_meeting_end(0);", BEGIN)
        self.assertIn("ESP_ERR_TIMEOUT", BEGIN)

    def test_writer_failure_clears_the_recording_state(self):
        fail = BEGIN.index("if (s_op_err != ESP_OK)")
        self.assertIn("s_recording = false", BEGIN[fail:])
        self.assertIn("s_current[0] = '\\0'", BEGIN[fail:])
        self.assertIn("return s_op_err", BEGIN[fail:])

    def test_name_is_only_reported_after_success(self):
        ok_check = BEGIN.index("if (s_op_err != ESP_OK)")
        named = BEGIN.index("strlcpy(name_out, m.name, name_cap)")
        self.assertLess(ok_check, named)


class WriterPathTest(unittest.TestCase):
    def test_write_gives_up_when_the_pool_is_empty(self):
        self.assertIn("pdMS_TO_TICKS(250)", WRITE)
        self.assertIn("return false", WRITE)
        self.assertIn("memcpy(blk->b, block, MUSE_MEETING_BLOCK_BYTES)", WRITE)

    def test_data_bytes_only_grow_on_a_full_successful_write(self):
        data = segment(WRITER, "m.kind == MSG_DATA", "} else {   /* MSG_END */")
        self.assertIn("fwrite(m.blk->b, 1, MUSE_MEETING_BLOCK_BYTES, s_fp)"
                      " != MUSE_MEETING_BLOCK_BYTES", data)
        wrote = data.index("s_data_bytes += MUSE_MEETING_BLOCK_BYTES")
        checked = data.index("!= MUSE_MEETING_BLOCK_BYTES")
        self.assertLess(checked, wrote)
        # The block returns to the free pool on both paths.
        self.assertIn("xQueueSend(s_freeq, &m.blk, 0)", data)

    def test_writer_bounds_what_a_power_cut_can_lose(self):
        self.assertIn("(s_data_bytes & 0x7fff) == 0", WRITER)
        self.assertIn("fflush(s_fp)", WRITER)

    def test_header_write_failure_removes_the_stub_file(self):
        begin = segment(WRITER, "m.kind == MSG_BEGIN", "} else if (m.kind == MSG_DATA)")
        self.assertIn("fwrite(WAV_HDR, 1, sizeof(WAV_HDR), s_fp) != sizeof(WAV_HDR)", begin)
        failed = begin.index("!= sizeof(WAV_HDR)")
        self.assertIn("remove(s_fp_path)", begin[failed:])

    def test_topped_session_with_audio_is_salvaged_by_backfill(self):
        begin = segment(WRITER, "m.kind == MSG_BEGIN", "} else if (m.kind == MSG_DATA)")
        # The salvage patches the OLD file's header: it must run before
        # the new file is opened and before the byte counter is reset
        # for the new session.
        salvage = begin.index("HDR_OFF_DATA_SIZE")
        self.assertLess(salvage, begin.index('fopen(s_fp_path, "wb")'))
        self.assertLess(salvage, begin.index("s_data_bytes = 0"))
        for offset in ("HDR_OFF_RIFF_SIZE", "HDR_OFF_FACT_SAMPLES", "HDR_OFF_DATA_SIZE"):
            self.assertIn(f"fseek(s_fp, {offset}, SEEK_SET)", begin)
        # The fact count is derived from whole counted blocks, the same
        # arithmetic MSG_END relies on: every MSG_DATA block is full.
        self.assertIn("(s_data_bytes / MUSE_MEETING_BLOCK_BYTES)", begin)
        self.assertIn("* MUSE_MEETING_BLOCK_SAMPLES", begin)
        self.assertIn("MEET_HDR_BYTES - 8 + s_data_bytes", begin)

    def test_topped_session_without_audio_is_removed(self):
        begin = segment(WRITER, "m.kind == MSG_BEGIN", "} else if (m.kind == MSG_DATA)")
        topped = begin.index("if (s_data_bytes == 0)")
        self.assertIn("remove(s_fp_path)", begin[topped:])
        # The removal still names the old file: it happens before
        # s_fp_path is overwritten with the new session's name.
        self.assertLess(topped, begin.index("snprintf(s_fp_path"))

    def test_salvage_never_touches_the_new_sessions_error(self):
        begin = segment(WRITER, "m.kind == MSG_BEGIN", "} else if (m.kind == MSG_DATA)")
        topped = begin[:begin.index("snprintf(s_fp_path")]
        self.assertNotIn("s_op_err =", topped)

    def test_op_err_is_reset_only_by_the_writer_at_begin(self):
        begin = segment(WRITER, "m.kind == MSG_BEGIN", "} else if (m.kind == MSG_DATA)")
        self.assertIn("s_op_err = ESP_OK", begin)
        # end() must not clear a mid-recording failure before reporting it.
        self.assertNotIn("s_op_err =", END)

    def test_end_patches_all_three_size_fields(self):
        end = WRITER[WRITER.index("/* MSG_END */"):]
        for offset in ("HDR_OFF_RIFF_SIZE", "HDR_OFF_FACT_SAMPLES", "HDR_OFF_DATA_SIZE"):
            self.assertIn(f"fseek(s_fp, {offset}, SEEK_SET)", end)
        self.assertIn("MEET_HDR_BYTES - 8 + s_data_bytes", end)

    def test_end_removes_a_zero_sample_recording(self):
        end = WRITER[WRITER.index("/* MSG_END */"):]
        self.assertIn("m.total_samples == 0 && s_data_bytes == 0", end)
        self.assertIn("remove(s_fp_path)", end)

    def test_end_reports_the_writers_error(self):
        self.assertIn("s_op_err : ESP_ERR_TIMEOUT", END)
        self.assertIn("s_recording = false", END)


class PowerLossSalvageTest(unittest.TestCase):
    """A power cut mid-recording kills the writer with the boot, so the
    topped-session salvage in the writer can never run for it: the file
    keeps a placeholder header over real audio. The boot-time prewarm
    scan is the rescue — same disposition (whole-block backfill / remove
    when empty), crash-safe if power dies again mid-salvage."""

    def test_scan_runs_in_the_boot_prewarm_before_unmount(self):
        # The prewarm is the only mount on an internal-RAM stack before
        # any session can finalize; the scan must happen while it holds
        # the mount, i.e. before it unmounts again to free the RAM.
        scan = MOUNT_FN.index("salvage_orphans()")
        self.assertLess(MOUNT_FN.index("mount_or_format_once()"), scan)
        self.assertLess(scan, MOUNT_FN.index("esp_vfs_fat_spiflash_unmount_rw_wl"))

    def test_scan_runs_nowhere_else(self):
        # begin() runs on the PSRAM-stack voice task (flash writes would
        # crash it) and list/dump can run beside a live recording; the
        # boot prewarm is the only call site.
        self.assertEqual(MEETING_C.count("salvage_orphans"), 2)  # def + call
        self.assertNotIn("salvage_one", BEGIN)
        self.assertNotIn("salvage_one", END)

    def test_scan_skips_the_file_being_recorded(self):
        # A meeting-mode device can auto-start a recording before the
        # prewarm runs; that file's zero header is legitimate.
        self.assertIn("bool recording = s_recording", SALVAGE_ALL)
        self.assertIn("strcmp(path + 6, current) == 0", SALVAGE_ALL)
        self.assertIn("continue", SALVAGE_ALL)

    def test_scan_walks_the_directory_like_the_list(self):
        # Enumeration through the name matcher, not the sequence:
        # a delete can leave a gap, and a gap-stopped scan would
        # leave every orphan after it unrescued — the same defect
        # the clear had (Codex review, 2026-11-20).
        self.assertIn("opendir(MEET_BASE)", SALVAGE_ALL)
        self.assertIn("meet_name_index(e->d_name, &idx)", SALVAGE_ALL)
        self.assertIn("salvage_one(path, (long)st.st_size)", SALVAGE_ALL)

    def test_finalized_files_are_left_alone(self):
        # All three size fields non-zero means MSG_END (or a salvage)
        # already patched the file; a padded tail block keeps fact
        # below the whole-block count but never at zero.
        self.assertIn("get_u32(hdr + HDR_OFF_RIFF_SIZE) != 0", SALVAGE_ONE)
        self.assertIn("get_u32(hdr + HDR_OFF_FACT_SAMPLES) != 0", SALVAGE_ONE)
        self.assertIn("get_u32(hdr + HDR_OFF_DATA_SIZE) != 0", SALVAGE_ONE)

    def test_foreign_layout_is_left_alone(self):
        for marker in ('"RIFF"', '"WAVE"', '"fmt "', '"fact"', '"data"'):
            self.assertIn(f"memcmp(hdr", SALVAGE_ONE)
            self.assertIn(marker, SALVAGE_ONE)

    def test_backfill_uses_whole_blocks_on_disk(self):
        self.assertIn("audio / MUSE_MEETING_BLOCK_BYTES * MUSE_MEETING_BLOCK_BYTES",
                      SALVAGE_ONE)
        self.assertIn("MEET_HDR_BYTES - 8 + whole", SALVAGE_ONE)
        self.assertIn("whole / MUSE_MEETING_BLOCK_BYTES * MUSE_MEETING_BLOCK_SAMPLES",
                      SALVAGE_ONE)
        for offset in ("HDR_OFF_RIFF_SIZE", "HDR_OFF_FACT_SAMPLES", "HDR_OFF_DATA_SIZE"):
            self.assertIn(f"fseek(f, {offset}, SEEK_SET)", SALVAGE_ONE)

    def test_partial_tail_is_truncated_before_the_patch(self):
        # Crash-safety of the salvage itself: truncate first, so a
        # second power cut leaves a zero header at a whole-block size
        # and the next boot redoes the job; a failed truncate must not
        # leave patched sizes disagreeing with the file length.
        trunc = SALVAGE_ONE.index("ftruncate(fileno(f), (off_t)(MEET_HDR_BYTES + whole))")
        patch = SALVAGE_ONE.index("fseek(f, HDR_OFF_RIFF_SIZE, SEEK_SET)")
        self.assertLess(trunc, patch)
        failed = SALVAGE_ONE.index("tail truncate failed")
        self.assertIn("return", SALVAGE_ONE[failed:])

    def test_no_whole_block_means_removal(self):
        # A stub shorter than a header, and a header with less than one
        # whole block after it, both hold no audio: remove, like the
        # writer's zero-block topped case.
        self.assertIn("if (size < MEET_HDR_BYTES)", SALVAGE_ONE)
        self.assertIn("if (whole == 0)", SALVAGE_ONE)
        self.assertEqual(SALVAGE_ONE.count("remove(path)"), 2)

    def test_salvage_never_touches_the_session_error(self):
        self.assertNotIn("s_op_err", SALVAGE_ONE)
        self.assertNotIn("s_op_err", SALVAGE_ALL)


class SessionPathTest(unittest.TestCase):
    def test_begin_failure_returns_the_error_to_the_caller(self):
        # Menu fix round (2026-11-18): a failed start used to latch
        # s_meet_failed and put up a plain caption that never expired —
        # one tap during a memory-tight moment branded storage dead for
        # the whole visit, and the caption outlived the mode itself.
        # The session now just reports the error; the caller's policy
        # (meeting_start_failed) retries transient failures quietly.
        self.assertIn("esp_err_t berr = muse_meeting_begin(", SESSION)
        begin_block = SESSION[:SESSION.index("return berr;")]
        self.assertNotIn("s_meet_failed = true", begin_block)
        self.assertNotIn("muse_state_set_caption", SESSION[:SESSION.index("muse_state_set_recording(true)")])
        self.assertIn("muse_state_set_mode(MUSE_MODE_IDLE)", SESSION)

    def test_stage_failure_ends_the_file_and_reports_memory(self):
        alloc = SESSION.index("if (!stage)")
        block = SESSION[alloc:SESSION.index("return ESP_ERR_NO_MEM;", alloc)]
        self.assertIn("muse_meeting_end(0)", block)
        self.assertIn("muse_state_set_mode(MUSE_MODE_IDLE)", block)
        self.assertIn("s_meet_err_oom = true", block)
        self.assertNotIn("muse_state_set_caption", block)

    def test_full_disk_ends_at_the_begin_reported_limit(self):
        self.assertIn("if (++blocks >= max_blocks)", SESSION)
        self.assertIn("full = true", SESSION)
        self.assertIn('"STORAGE FULL - SAVED %s"', SESSION)
        # The saved-on-full hint is formatted through the language
        # lookup, like captions are: set_hint() only ever sees the
        # finished string, which no table entry could match, so
        # without this the Chinese wording could never show.
        self.assertIn('muse_lang_message("STORAGE FULL - SAVED %s")', SESSION)
        self.assertIn('{ "STORAGE FULL - SAVED %s", "存储已满，已保存 %s" }', LANG_ZH_C)

    def test_a_full_disk_start_is_flagged_as_full_not_storage(self):
        # meeting_start_failed words its report from these flags: a
        # begin() that refused for space must arrive there as "full",
        # and the stage allocation must not inherit a stale full flag.
        self.assertIn("s_meet_err_full = berr == MUSE_MEETING_ERR_FULL", SESSION)
        alloc = SESSION.index("if (!stage)")
        block = SESSION[alloc:SESSION.index("return ESP_ERR_NO_MEM;", alloc)]
        self.assertIn("s_meet_err_full = false", block)
        self.assertIn('{ "MEETING STORAGE FULL", "会议存储已满" }', LANG_ZH_C)

    def test_only_a_confirming_press_stops_and_no_epoch_can_veto_it(self):
        # Hugh's flow (2026-11-22): a press stops the recording only
        # while an end request from the screen is pending; a bare
        # press earns the reminder caption instead. Still no epoch
        # check: an epoch bumped by a full input queue must not leave
        # a recording unstoppable once the user does confirm.
        drain = SESSION[SESSION.index("while (xQueueReceive(s_queue, &ev, 0) == pdTRUE)"):]
        self.assertIn("if (ev.type == MUSE_PTT_DOWN)", drain)
        self.assertLess(drain.index("if (end_ask)"), drain.index("stop_press = true"))
        self.assertIn('muse_state_set_caption("TAP END MEETING FIRST")', drain)
        self.assertNotIn("ev.epoch", SESSION)
        self.assertNotIn(".epoch ==", SESSION)

    def test_leaving_the_mode_or_shutting_down_stops(self):
        self.assertIn("muse_settings_gadget_mode() != MUSE_GADGET_MODE_MEETING", SESSION)
        self.assertIn("atomic_load(&s_shutdown)", SESSION)

    def test_audio_error_drops_the_staged_tail(self):
        self.assertIn("if (!error && staged > 0)", SESSION)
        tail = SESSION[SESSION.index("if (!error && staged > 0)"):]
        self.assertIn("stage[i] = stage[staged - 1]", tail)  # pad with last sample

    def test_fact_count_is_written_samples_not_captured(self):
        self.assertIn("enc_samples += MUSE_MEETING_BLOCK_SAMPLES", SESSION)
        self.assertIn("enc_samples += tail_samples", SESSION)
        self.assertIn("muse_meeting_end(enc_samples)", SESSION)
        self.assertNotIn("muse_meeting_end(total)", SESSION)
        self.assertIn("enc_samples / MUSE_AUDIO_RATE", SESSION)

    def test_write_failure_is_an_early_stop_not_a_clean_save(self):
        self.assertIn("if (!muse_meeting_write(block))", SESSION)
        self.assertIn('"SAVED %s (STOPPED EARLY)"', SESSION)

    def test_failed_save_is_a_caption_that_stays(self):
        self.assertIn('muse_state_set_caption("MEETING SAVE FAILED")', SESSION)
        self.assertNotIn('muse_state_set_hint("MEETING SAVE FAILED")', SESSION)

    def test_recording_flag_drops_before_finalize(self):
        cleared = SESSION.index("muse_state_set_recording(false)")
        ended = SESSION.index("muse_meeting_end(enc_samples)")
        self.assertLess(cleared, ended)


class StartFailurePolicyTest(unittest.TestCase):
    """The caller-side policy for a meeting that won't start (menu fix
    round, 2026-11-18; starts became explicit in Hugh's flow,
    2026-11-22): failed attempts are throttled, a stuck one reports
    as an expiring hint, and a mode switch dismisses it."""

    def test_failed_attempts_are_throttled_before_any_report(self):
        self.assertIn("s_meet_tries >= MEET_RETRY_TRIES", START_FAILED)
        self.assertIn("s_meet_retry_at_us = esp_timer_get_time() + MEET_RETRY_DELAY_US", START_FAILED)
        task = VOICE_C[VOICE_C.index("static void voice_task("):]
        self.assertIn("esp_timer_get_time() >= s_meet_retry_at_us", task)
        self.assertIn("meeting_start_failed(merr)", task)

    def test_a_stuck_failure_reports_as_a_hint_never_a_caption(self):
        self.assertIn("muse_state_set_hint(msg)", START_FAILED)
        # Only the stage allocation reports as memory, and a full disk
        # reports as full (its own begin() code since 2026-11-20): the
        # three failure kinds word three different reports.
        self.assertIn('s_meet_err_oom ? "MEETING OUT OF MEMORY"', START_FAILED)
        self.assertIn('s_meet_err_full ? "MEETING STORAGE FULL"', START_FAILED)
        self.assertIn('"MEETING STORAGE UNAVAILABLE"', START_FAILED)
        self.assertNotIn('muse_state_set_caption("MEETING STORAGE UNAVAILABLE")', VOICE_C)
        self.assertNotIn('muse_state_set_caption("MEETING OUT OF MEMORY")', VOICE_C)

    def test_no_partition_is_a_hard_failure_that_latches_at_once(self):
        self.assertIn("err == ESP_ERR_NOT_FOUND", START_FAILED)
        self.assertIn("s_meet_failed = true", START_FAILED)

    def test_mode_switch_dismisses_the_leftover_hint(self):
        task = VOICE_C[VOICE_C.index("static void voice_task("):]
        self.assertIn("gmode != s_last_gmode", task)
        self.assertIn("muse_state_expire_hint();", task)

    def test_a_session_adopts_the_mode_it_ends_in(self):
        # A recording stopped BY a mode change posts its SAVED hint after
        # the switch: the dismissal must not take it for a leftover.
        self.assertIn("s_last_gmode = muse_settings_gadget_mode();", SESSION)

    def test_a_start_needs_an_explicit_request(self):
        # Nothing starts on its own any more (Hugh's flow, 2026-11-22):
        # the meeting branch runs a session only for a posted request
        # or the press path's latch, and never consumes the queue
        # itself — a queued press belongs to the press path.
        task = VOICE_C[VOICE_C.index("static void voice_task("):]
        branch = task[task.index("if (gmode == MUSE_GADGET_MODE_MEETING)"):]
        branch = branch[:branch.index("idle_capture();")]
        self.assertIn("muse_state_meeting_take_request()", branch)
        self.assertIn("s_meet_start_req", branch)
        self.assertNotIn("xQueuePeek", branch)
        self.assertNotIn("press_queued", VOICE_C)

    def test_a_press_retries_a_latched_failure(self):
        task = VOICE_C[VOICE_C.index("static void voice_task("):]
        press = task[task.index("A press outside a running meeting session"):]
        self.assertIn("s_meet_failed = false", press)
        self.assertIn("s_meet_start_req = true", press)
        self.assertNotIn('muse_state_set_hint("MEETING - STARTING")', press)
        self.assertNotIn('muse_state_set_caption("MEETING STORAGE UNAVAILABLE")', press)


class MeetingEntryFlowTest(unittest.TestCase):
    """Hugh's meeting entry flow (2026-11-22), replacing auto-start:
    entering the mode only asks; the band's button or the top key
    starts; ending takes the on-screen End meeting and then a
    confirming press; afterwards the prompt is back for the next one.
    The state channel is muse_state_meeting_*; the voice task owns
    the transitions, the UI only publishes requests."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.task = VOICE_C[VOICE_C.index("static void voice_task("):]
        cls.state_c = (ROOT / "components/muse/muse_state.c").read_text()
        cls.state_h = (ROOT / "components/muse/muse_state.h").read_text()
        cls.ui_c = (ROOT / "components/muse/muse_ui.c").read_text()

    def test_state_channel_exists_and_take_clears(self):
        for name in ("MUSE_MEET_UI_ASK", "MUSE_MEET_UI_RECORDING", "MUSE_MEET_UI_CONFIRM",
                     "MUSE_MEET_REQ_START", "MUSE_MEET_REQ_END_ASK", "MUSE_MEET_REQ_END_CANCEL"):
            self.assertIn(name, self.state_h)
        take = segment(self.state_c, "int muse_state_meeting_take_request(void)",
                       "\n}\n")
        self.assertIn("s_meeting_req = MUSE_MEET_REQ_NONE", take)

    def test_entering_the_mode_only_asks(self):
        branch = self.task[self.task.index("if (gmode == MUSE_GADGET_MODE_MEETING)"):]
        branch = branch[:branch.index("idle_capture();")]
        self.assertIn("muse_state_meeting_set_ui(MUSE_MEET_UI_ASK)", branch)
        # A session call exists in the branch, but only behind the
        # explicit-start gate.
        gate = branch.index("bool start = ")
        call = branch.index("meeting_session()")
        self.assertLess(gate, call)

    def test_leaving_the_mode_clears_the_flow(self):
        branch = self.task[self.task.index("if (gmode == MUSE_GADGET_MODE_MEETING)"):]
        self.assertIn("muse_state_meeting_set_ui(MUSE_MEET_UI_NONE)", branch)

    def test_session_publishes_recording_and_returns_to_ask(self):
        self.assertIn("muse_state_meeting_set_ui(MUSE_MEET_UI_RECORDING)", SESSION)
        branch = self.task[self.task.index("if (gmode == MUSE_GADGET_MODE_MEETING)"):]
        self.assertIn("? MUSE_MEET_UI_ASK", branch)

    def test_end_ask_confirm_and_lapse(self):
        self.assertIn("req == MUSE_MEET_REQ_END_ASK", SESSION)
        self.assertIn("muse_state_meeting_set_ui(MUSE_MEET_UI_CONFIRM)", SESSION)
        self.assertIn('muse_state_set_caption("PRESS TOP KEY TO END")', SESSION)
        self.assertIn('{ "PRESS TOP KEY TO END", "按顶部键确认结束" }', LANG_ZH_C)
        # Unconfirmed, the prompt lapses and the recording goes on.
        self.assertIn("esp_timer_get_time() >= end_deadline_us", SESSION)
        self.assertIn("req == MUSE_MEET_REQ_END_CANCEL", SESSION)

    def test_bare_press_nags_instead_of_stopping(self):
        self.assertIn("nag_until_us = esp_timer_get_time() + MEET_NAG_US", SESSION)
        self.assertIn('{ "TAP END MEETING FIRST", "先点屏幕上的结束会议" }', LANG_ZH_C)

    def test_band_button_posts_the_three_requests(self):
        handler = segment(self.ui_c, "static void on_meet_btn(", "\n}\n")
        self.assertIn("MUSE_MEET_REQ_START", handler)
        self.assertIn("MUSE_MEET_REQ_END_ASK", handler)
        self.assertIn("MUSE_MEET_REQ_END_CANCEL", handler)
        self.assertIn("lv_obj_add_event_cb(s_meet_btn, on_meet_btn, LV_EVENT_CLICKED, NULL)",
                      self.ui_c)
        # The button stands alone inside the band, clear of the page
        # dots down at the bottom arc (1122i): TOP_MID +76 in band
        # coords puts its lower edge above the dots' row.
        self.assertIn("lv_obj_align(s_meet_btn, LV_ALIGN_TOP_MID, 0, 76)", self.ui_c)
        # Nothing overlaps the dots any more, so the band update no
        # longer touches them (the 1122h hide-while-up rule is gone).
        update = segment(self.ui_c, "static void meeting_band_update(", "\n}\n")
        self.assertNotIn("s_dots", update)

    def test_ask_prompt_lives_in_the_band(self):
        update = segment(self.ui_c, "static void meeting_band_update(", "\n}\n")
        self.assertIn("MUSE_MEET_UI_ASK", update)
        self.assertIn("要开始会议记录吗？", update)
        self.assertIn("开始会议记录", self.ui_c)
        self.assertIn("结束会议", self.ui_c)

    def test_leaving_meeting_takes_the_ask_prompt_down(self):
        # Hugh (2026-11-24): switching from Meeting back to Voice
        # talk left "Start meeting recording?" on the face. The
        # take-down sat in a tail branch that read s_meet_prompt
        # after the transition block had already cleared it, so it
        # never fired. It now runs inside the transition, guarded by
        # the still-set flag, before the flag is cleared — and the
        # dead tail branch is gone.
        update = segment(self.ui_c, "static void meeting_band_update(", "\n}\n")
        transition = segment(update, "if (ms != s_meet_shown)", "\n    }\n")
        self.assertIn("ms == MUSE_MEET_UI_NONE && s_meet_prompt && !text_up", transition)
        self.assertIn('lv_label_set_text(s_caption_lbl, "")', transition)
        self.assertIn("lv_obj_add_flag(s_dialog, LV_OBJ_FLAG_HIDDEN)", transition)
        self.assertLess(transition.index("lv_obj_add_flag(s_dialog, LV_OBJ_FLAG_HIDDEN)"),
                        transition.index("s_meet_prompt = false"))
        self.assertNotIn("else if (ms == MUSE_MEET_UI_NONE", update)

    def test_entering_meeting_returns_to_the_face(self):
        tick = segment(self.ui_c, "static void update_status(", "\nstatic void boot_hint_tick")
        self.assertIn("gmode_now == MUSE_GADGET_MODE_MEETING", tick)
        self.assertIn("lv_tileview_set_tile(s_tv, s_face, LV_ANIM_OFF)", tick)
        self.assertIn("meeting_band_update(caption)", tick)

    def test_console_can_stand_in_for_the_button(self):
        self.assertIn('!strcmp(line, "meet.start")', INPUT_C)
        self.assertIn('!strcmp(line, "meet.end")', INPUT_C)
        self.assertIn("MUSE_MEET_REQ_END_ASK", INPUT_C)

    def test_bench_handles_drive_the_real_settings(self):
        # 1123i bench handles, same pattern as set.bright/set.sleep:
        # the real NVS-backed setters the fingers drive, so the
        # speaker/volume sync is provable hands-free — plus the
        # band-state probe the prompt check reads.
        self.assertIn('!strncmp(line, "set.speaker=", 12)', INPUT_C)
        self.assertIn("muse_settings_set_speaker_on(true)", INPUT_C)
        self.assertIn("muse_settings_set_speaker_on(false)", INPUT_C)
        self.assertIn('!strncmp(line, "set.vol=", 8)', INPUT_C)
        self.assertIn("muse_settings_set_volume(atoi(line + 8))", INPUT_C)
        self.assertIn('!strcmp(line, "ui.band")', INPUT_C)
        self.assertIn("muse_ui_bench_band()", INPUT_C)
        self.assertIn("muse_ui_bench_band(void)", self.ui_c)


class InitRetryTest(unittest.TestCase):
    """A first init that loses the boot-time memory race must not poison
    meeting storage for the whole boot: the done state latches only on
    success, a failure re-arms for the next caller's single retry, and a
    partial setup is undone so the retry starts from nothing."""

    def test_init_latches_done_only_on_success(self):
        self.assertIn("atomic_store(&s_init_state, err == ESP_OK ? 2 : 0)",
                      INIT_ONCE)

    def test_init_failure_is_logged_for_the_retry(self):
        self.assertIn("setup failed: %s (next use retries)", INIT_ONCE)

    def test_lock_latches_only_once_the_mutex_exists(self):
        created = LOCK_INIT.index("if (s_lock) {")
        latched = LOCK_INIT.index("atomic_store(&s_lock_state, 2)")
        self.assertLess(created, latched)
        self.assertIn("atomic_store(&s_lock_state, 0)", LOCK_INIT)

    def test_partial_setup_is_undone_before_a_retry(self):
        for handle in ("s_wq", "s_freeq", "s_done"):
            self.assertIn(f"{handle} = NULL", SETUP_UNDO)
        self.assertIn("heap_caps_free(pool)", SETUP_UNDO)
        # Every failure exit of setup() (allocations, a short pool,
        # writer creation) undoes before returning NO_MEM.
        self.assertEqual(SETUP.count("setup_undo(pool)"), 3)

    def test_pool_is_claimed_a_block_at_a_time(self):
        # 1123o boot-reserve round: the one 24 KB contiguous claim
        # failed NO_MEM in the fragmented steady state (largest
        # run 12–18 KB) although tens of KB were free in pieces.
        # Blocks travel by pointer, so claim them one by one —
        # and a short pool must fail the setup, never quietly
        # queue fewer blocks than MEET_POOL_BLOCKS.
        self.assertNotIn("heap_caps_malloc(MEET_POOL_BLOCKS * sizeof(meet_blk_t)",
                         SETUP)
        self.assertIn("heap_caps_malloc(sizeof(meet_blk_t), MALLOC_CAP_SPIRAM)",
                      SETUP)
        self.assertIn("uxQueueMessagesWaiting(s_freeq) != MEET_POOL_BLOCKS",
                      SETUP)

    def test_writer_task_keeps_its_internal_stack(self):
        # V1.1 lesson: the writer stack stays in internal RAM (safe
        # under flash writes); retry support must not move it to PSRAM.
        # Since the 2026-11-20 fix the stack is static (.bss) instead of
        # a dynamic xTaskCreate allocation: a runtime 4 KB heap block is
        # exactly what the settled heap cannot provide (the largest free
        # block sits below 4 KB once the VM session is up and frames are
        # playing, so setup failed ESP_ERR_NO_MEM on every attempt),
        # while a link-time array is internal and contiguous by
        # construction. The creation mechanism changed; the internal-
        # stack contract this test exists for did not.
        self.assertIn('xTaskCreateStatic(writer_task, "muse_meet_wr"', SETUP)
        self.assertNotIn("xTaskCreate(writer_task", SETUP)
        self.assertNotIn("xTaskCreateWithCaps", SETUP)
        decl = re.search(r"static StackType_t s_writer_stack\[", MEETING_C)
        self.assertIsNotNone(decl)
        # The array must stay plain .bss: no attribute on its line or
        # the line before it may park it in PSRAM (EXT_RAM_BSS_ATTR)
        # or any other section.
        line_start = MEETING_C.rindex("\n", 0, decl.start()) + 1
        prev_start = MEETING_C.rindex("\n", 0, line_start - 1) + 1 if line_start >= 2 else 0
        self.assertNotIn("ATTR", MEETING_C[prev_start:MEETING_C.index("\n", decl.start())])
        # A floor, not the exact size: the size is set from the measured
        # high-water mark (see the next test) and may be re-tuned.
        self.assertGreaterEqual(define_int(MEETING_C, "MEET_WRITER_STACK_BYTES"), 2048)

    def test_writer_logs_its_stack_high_water_mark(self):
        # The static stack size is justified by measurement, so the
        # measurement must keep happening: the writer reports its stack
        # high-water mark (converted from words to bytes) when a
        # recording ends.
        self.assertIn("uxTaskGetStackHighWaterMark(NULL)", WRITER)
        self.assertIn("sizeof(StackType_t)", WRITER)


class ConsoleGuardTest(unittest.TestCase):
    def test_dump_refuses_the_file_being_recorded(self):
        dump = MEETING_C[MEETING_C.index("bool muse_meeting_console_dump(int index)"):]
        self.assertIn("is being recorded", dump)
        self.assertIn("recording && !strcmp(path + 6, current)", dump)

    def test_dump_index_is_bounded(self):
        dump = MEETING_C[MEETING_C.index("bool muse_meeting_console_dump(int index)"):]
        self.assertIn("index < 1 || index > 9999", dump)


class DeletePathTest(unittest.TestCase):
    """Deleting recordings (2026-11-20): recordings used to be
    write-only — no API, no console command, no menu path could remove
    one, so the ~26 minutes of storage filled for good. The delete
    entry points keep the module's disciplines: the index is the only
    name a caller can express, the unlink runs on the writer task, and
    a recording in progress refuses."""

    def test_the_api_is_declared_with_the_modules_index(self):
        self.assertIn("esp_err_t muse_meeting_delete(int index)", MEETING_H)
        self.assertIn("esp_err_t muse_meeting_clear(int *deleted_out)", MEETING_H)
        self.assertIn("void muse_meeting_console_delete(int index)", MEETING_H)
        self.assertIn("void muse_meeting_console_clear(void)", MEETING_H)

    def test_the_unlink_runs_on_the_writer_task(self):
        # A delete changes the FAT — a flash write — so, like the
        # free-space query (MSG_SPACE), it is a writer message with
        # the s_done handshake, never a remove() on the asking task:
        # the console side of the module contains no unlink at all.
        asking = MEETING_C[MEETING_C.index("static esp_err_t delete_handshake("):]
        self.assertNotIn("remove(", asking)
        self.assertNotIn("unlink(", asking)
        self.assertIn("delete_handshake(MSG_DELETE, index, NULL)", asking)
        self.assertIn("delete_handshake(MSG_CLEAR, 0, deleted_out)", asking)
        one = segment(WRITER, "m.kind == MSG_DELETE", "} else if (m.kind == MSG_CLEAR)")
        self.assertIn('MEET_BASE "/MEET%04d.WAV", m.index', one)
        self.assertIn("remove(path)", one)

    def test_only_recording_names_can_be_built(self):
        # The delete branch builds its path from the index alone.
        # The clear branch enumerates the directory and removes only
        # entries the recording-name matcher accepts — it first
        # walked the sequence like the old list, but one delete
        # leaves a gap, and a gap-stopped clear reported success
        # while later recordings stayed behind, invisible to the
        # list as well (Codex review, 2026-11-20). Frame assets have
        # no name in the matcher's shape, so they are unreachable.
        clear = segment(WRITER, "m.kind == MSG_CLEAR", "} else {   /* MSG_END */")
        self.assertIn("opendir(MEET_BASE)", clear)
        self.assertIn("meet_name_index(e->d_name, &idx)", clear)
        self.assertIn("remove(victim)", clear)
        self.assertIn("s_del_count++", clear)
        self.assertNotIn('MEET%04d.WAV", i', clear)

    def test_the_open_file_is_refused_twice(self):
        # The API refuses while a recording is armed (under s_lock,
        # where begin() arms it), and the writer refuses its own open
        # file again when the message lands: a begin() racing the
        # delete cannot lose the recording it is starting.
        prepare = segment(MEETING_C, "static esp_err_t delete_prepare(void)",
                          "\nesp_err_t muse_meeting_delete(")
        self.assertIn("s_recording", prepare)
        self.assertIn("ESP_ERR_INVALID_STATE", prepare)
        one = segment(WRITER, "m.kind == MSG_DELETE", "} else if (m.kind == MSG_CLEAR)")
        self.assertIn("s_fp && !strcmp(path, s_fp_path)", one)
        clear = segment(WRITER, "m.kind == MSG_CLEAR", "} else {   /* MSG_END */")
        self.assertIn("s_fp && !strcmp(path, s_fp_path)", clear)

    def test_delete_index_is_bounded_like_dumps(self):
        delete = segment(MEETING_C, "esp_err_t muse_meeting_delete(int index)",
                         "\nesp_err_t muse_meeting_clear(")
        self.assertIn("index < 1 || index > 9999", delete)
        self.assertIn("ESP_ERR_INVALID_ARG", delete)

    def test_console_commands_dispatch(self):
        self.assertIn('!strncmp(line, "meet.del=", 9)', INPUT_C)
        # The destructive command parses strictly: atoi("1junk")
        # would silently delete MEET0001.WAV (Codex review,
        # 2026-11-20), and even strtol accepts "+1" and leading
        # spaces — so the argument is checked digit by digit.
        self.assertIn("arg[i] < '0' || arg[i] > '9'", INPUT_C)
        self.assertIn("v > 9999", INPUT_C)
        self.assertNotIn("muse_meeting_console_delete(atoi", INPUT_C)
        self.assertNotIn("strtol(arg", INPUT_C)
        self.assertIn('!strcmp(line, "meet.clear")', INPUT_C)
        self.assertIn("muse_meeting_console_clear()", INPUT_C)
        # The number means the same recording as in list and dump:
        # the deleted report names it with the same pattern.
        self.assertIn('@meet.deleted {\\"name\\":\\"MEET%04d.WAV\\"}', MEETING_C)
        self.assertIn('@meet.cleared {\\"count\\":%d}', MEETING_C)

    def test_deletes_have_their_own_completion_channel(self):
        # s_done / s_op_err belong to the voice path: begin, space
        # and end wait there from the one voice task, sequentially.
        # A console delete on the same semaphore could have its ack
        # stolen by a begin() — begin would read the delete's result
        # while its own BEGIN still sat queued behind the delete,
        # and the writer would open a file nobody is recording to
        # (Codex review, 2026-11-20). Deletes ack on s_del_done and
        # report in s_del_err instead.
        self.assertIn("static SemaphoreHandle_t s_del_done", MEETING_C)
        self.assertIn("static volatile esp_err_t s_del_err", MEETING_C)
        one = segment(WRITER, "m.kind == MSG_DELETE", "} else if (m.kind == MSG_CLEAR)")
        clear = segment(WRITER, "m.kind == MSG_CLEAR", "} else {   /* MSG_END */")
        for branch in (one, clear):
            self.assertIn("xSemaphoreGive(s_del_done)", branch)
            self.assertNotIn("xSemaphoreGive(s_done)", branch)
            self.assertIn("s_del_err", branch)
        shake = segment(MEETING_C, "static esp_err_t delete_handshake(",
                        "\n/* The delete entry points")
        self.assertIn("return s_del_err", shake)
        # Completions are matched by seq: a delete that was already
        # executing when its caller timed out still acks, and the
        # next caller must not read that ack as its own result.
        self.assertIn("s_del_ack_seq == seq", shake)
        for branch in (one, clear):
            self.assertIn("s_del_ack_seq = m.seq", branch)

    def test_a_timed_out_delete_never_executes_late(self):
        # The message carries the caller's deadline; a writer that
        # only reaches it afterwards drops it unexecuted and
        # unacked, so a delete reported as timed out cannot change
        # the store afterwards.
        self.assertIn("int64_t deadline_us", MEETING_C)
        # One 10 s envelope covers queueing and waiting together.
        self.assertIn("int64_t deadline = esp_timer_get_time() + 10000000", MEETING_C)
        self.assertIn(".deadline_us = deadline", MEETING_C)
        for marker in ("m.kind == MSG_DELETE", "m.kind == MSG_CLEAR"):
            branch = segment(WRITER, marker, "xSemaphoreGive(s_del_done)")
            self.assertIn("esp_timer_get_time() > m.deadline_us", branch)
        # Queueing is part of the call's budget, not portMAX_DELAY.
        shake = segment(MEETING_C, "static esp_err_t delete_handshake(",
                        "\n/* The delete entry points")
        self.assertIn("pdMS_TO_TICKS(2000)", shake)

    def test_only_a_missing_file_is_no_such_recording(self):
        one = segment(WRITER, "m.kind == MSG_DELETE", "} else if (m.kind == MSG_CLEAR)")
        self.assertIn("errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL", one)

    def test_the_name_matcher_accepts_recordings_only(self):
        matcher = segment(MEETING_C, "static bool meet_name_index(", "\nstatic void writer_task(")
        self.assertIn("strlen(name) != 12", matcher)
        self.assertIn('memcmp(name, "MEET", 4)', matcher)
        self.assertIn('memcmp(name + 8, ".WAV", 4)', matcher)

    def test_a_partial_clear_reports_how_far_it_got(self):
        self.assertIn("after %d deleted", MEETING_C)

    def test_scans_require_regular_files_and_honest_reads(self):
        # The name matcher matches names only: a directory called
        # MEET0001.WAV is not a recording, and no scan may touch or
        # present it as one. And readdir's NULL means EOF *or* a
        # read failure — a failed scan must not ack success over
        # files still present (Codex re-review, 2026-11-20).
        one = segment(WRITER, "m.kind == MSG_DELETE", "} else if (m.kind == MSG_CLEAR)")
        clear = segment(WRITER, "m.kind == MSG_CLEAR", "} else {   /* MSG_END */")
        self.assertIn("!S_ISREG(st.st_mode)", one)
        self.assertIn("!S_ISREG(vst.st_mode)", clear)
        self.assertIn("read_err", clear)
        self.assertIn("!S_ISREG(st.st_mode)", SALVAGE_ALL)
        lst = segment(MEETING_C, "void muse_meeting_console_list(void)",
                      "\nbool muse_meeting_console_dump(")
        self.assertIn("!S_ISREG(st.st_mode)", lst)
        self.assertIn("errno != 0", lst)

    def test_the_full_code_cannot_come_from_the_fat_stack(self):
        # MUSE_MEETING_ERR_FULL aliases ESP_ERR_INVALID_SIZE, which
        # the wear-levelling block-device layer can return: begin()
        # maps that code to ESP_FAIL at both FAT-stack seams (mount
        # result, space-query result), so only the space gate itself
        # can produce the full report.
        self.assertIn("err == MUSE_MEETING_ERR_FULL ? ESP_FAIL : err", BEGIN)
        self.assertIn("s_op_err == MUSE_MEETING_ERR_FULL ? ESP_FAIL : s_op_err", BEGIN)


class ListEnumerationTest(unittest.TestCase):
    """The console list enumerates the directory through the same
    name matcher as clear and salvage: with sequence scanning, one
    deleted recording hid every later one from the list, so an
    operator could read count=0 on a store that still held files."""

    def test_the_list_enumerates_and_sorts(self):
        lst = segment(MEETING_C, "void muse_meeting_console_list(void)",
                      "\nbool muse_meeting_console_dump(")
        self.assertIn("opendir(MEET_BASE)", lst)
        self.assertIn("meet_name_index(e->d_name, &idx)", lst)
        self.assertIn("idxs[at] = idx", lst)
        self.assertIn("@meet.list_end", lst)


def assemble(out: Path, guide: str | None) -> subprocess.CompletedProcess:
    defines = [f"-DCONFIG_MUSE_DEVICE_GUIDE={guide}"] if guide else []
    return subprocess.run(
        ["cmake", f"-DGUIDE_OUT={out}", *defines, "-P",
         str(ROOT / "cmake/device_guide.cmake")],
        capture_output=True, text=True)


def flat(text: str) -> str:
    """CMake wraps its error messages to the terminal width, and the wrap
    point moves with the length of the paths in the message (a long
    TMPDIR alone is enough). Match refusal phrases on whitespace-flattened
    stderr so the assertion does not depend on where the wrap landed."""
    return " ".join(text.split())


@unittest.skipUnless(shutil.which("cmake"), "cmake unavailable")
class DeviceGuideAssemblyTest(unittest.TestCase):
    def test_overlay_selects_the_project_guide(self):
        self.assertIn('CONFIG_MUSE_DEVICE_GUIDE="devices/guides/muse-gadget-175c.md"',
                      OVERLAY)

    def test_project_guide_assembles_to_the_pinned_bytes(self):
        with tempfile.TemporaryDirectory() as name:
            out = Path(name) / "guide.md"
            ran = assemble(out, "devices/guides/muse-gadget-175c.md")
            self.assertEqual(ran.returncode, 0, ran.stderr)
            data = out.read_bytes()
            self.assertEqual(len(data), GUIDE_ASSEMBLED_BYTES)
            self.assertEqual(hashlib.sha256(data).hexdigest(), GUIDE_ASSEMBLED_SHA256)

    def test_project_guide_says_what_the_firmware_does(self):
        with tempfile.TemporaryDirectory() as name:
            out = Path(name) / "guide.md"
            self.assertEqual(assemble(out, "devices/guides/muse-gadget-175c.md").returncode, 0)
            text = out.read_text()
            self.assertTrue(text.startswith("# Muse desk gadget (project build)"))
            self.assertNotIn("<!--", text)  # license comment stripped
            for phrase in ("two buttons", "Voice talk", "Text replies", "Meeting",
                           "nothing records until the owner taps", "stored only on the gadget",
                           "nothing is uploaded", "quick settings", "swiping right", "volume"):
                self.assertIn(phrase, text)

    def test_default_guide_still_assembles(self):
        with tempfile.TemporaryDirectory() as name:
            out = Path(name) / "guide.md"
            ran = assemble(out, None)
            self.assertEqual(ran.returncode, 0, ran.stderr)
            self.assertTrue(out.read_text().startswith("# "))

    def test_leading_comment_is_stripped_from_a_synthetic_guide(self):
        with tempfile.TemporaryDirectory() as name:
            src = Path(name) / "g.md"
            src.write_text("<!-- license\nheader -->\n# Synthetic\n\nBody.\n")
            out = Path(name) / "out.md"
            ran = assemble(out, str(src))
            self.assertEqual(ran.returncode, 0, ran.stderr)
            self.assertEqual(out.read_text(), "# Synthetic\n\nBody.\n")

    def test_missing_guide_is_refused(self):
        with tempfile.TemporaryDirectory() as name:
            ran = assemble(Path(name) / "out.md", "no/such-guide.md")
            self.assertNotEqual(ran.returncode, 0)
            self.assertIn("not found", flat(ran.stderr))

    def test_unterminated_comment_is_refused(self):
        with tempfile.TemporaryDirectory() as name:
            src = Path(name) / "g.md"
            src.write_text("<!-- never closed\n# Hi\n")
            ran = assemble(Path(name) / "out.md", str(src))
            self.assertNotEqual(ran.returncode, 0)
            self.assertIn("unterminated HTML comment", flat(ran.stderr))

    def test_empty_guide_is_refused(self):
        with tempfile.TemporaryDirectory() as name:
            src = Path(name) / "g.md"
            src.write_text("<!-- only a comment -->\n")
            ran = assemble(Path(name) / "out.md", str(src))
            self.assertNotEqual(ran.returncode, 0)
            self.assertIn("must be 1 to 4096", flat(ran.stderr))

    def test_oversize_guide_is_refused(self):
        with tempfile.TemporaryDirectory() as name:
            src = Path(name) / "g.md"
            src.write_text("# Big\n" + "x" * 5000 + "\n")
            ran = assemble(Path(name) / "out.md", str(src))
            self.assertNotEqual(ran.returncode, 0)
            self.assertIn("must be 1 to 4096", flat(ran.stderr))


if __name__ == "__main__":
    unittest.main()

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

"""Wake-word spike (bench only): MultiNet English feasibility.

Hugh's gate (2026-11-24): the detector may only run while the
gadget is on external power and either in the charging standby or
awake and idle — never while asleep. The spike is bench-only end to
end: its own Kconfig switch (default n), its own sdkconfig overlay,
its own partition table (the ota_1 slot relabelled "model"), and
console commands the release dispatch never sees. These tests pin
that shape so the spike cannot leak into a formal build.
"""

import os
import re
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
MUSE = os.path.join(ROOT, "components", "muse")


def read(*parts):
    with open(os.path.join(*parts), encoding="utf-8") as f:
        return f.read()


class WakeSpike(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.spike = read(MUSE, "muse_wakespike.c")
        cls.cmake = read(MUSE, "CMakeLists.txt")
        cls.kconfig = read(MUSE, "Kconfig")
        cls.input_c = read(MUSE, "muse_input.c")
        cls.overlay = read(ROOT, "devices", "sdkconfig.muse-wakespike")
        cls.parts = read(ROOT, "partitions_muse_gadget_spike.csv")
        cls.stock_parts = read(ROOT, "partitions_muse_gadget.csv")

    def test_compiled_only_under_the_spike_switch(self):
        self.assertIn('if(CONFIG_MUSE_WAKE_SPIKE)\n        list(APPEND srcs "muse_wakespike.c")',
                      self.cmake)
        m = re.search(r"config MUSE_WAKE_SPIKE(.{0,400})", self.kconfig, re.S)
        self.assertIsNotNone(m)
        self.assertIn("default n", m.group(1))
        self.assertIn("depends on MUSE_BOARD_WAVESHARE_S3_175C", m.group(1))

    def test_release_overlays_never_enable_it(self):
        for name in os.listdir(os.path.join(ROOT, "devices")):
            if not name.startswith("sdkconfig.") or name == "sdkconfig.muse-wakespike":
                continue
            body = read(ROOT, "devices", name)
            self.assertNotIn("MUSE_WAKE_SPIKE=y", body, name)

    def test_overlay_selects_model_and_partitions(self):
        self.assertIn("CONFIG_MUSE_WAKE_SPIKE=y", self.overlay)
        self.assertIn('CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions_muse_gadget_spike.csv"',
                      self.overlay)
        self.assertIn("CONFIG_SR_MN_EN_MULTINET5_SINGLE_RECOGNITION_QUANT8=y",
                      self.overlay)

    def test_spike_partitions_only_rebalance_the_app_slots(self):
        def rows(text):
            out = {}
            for line in text.splitlines():
                line = line.strip()
                if not line or line.startswith("#"):
                    continue
                f = [x.strip() for x in line.split(",")]
                out[f[0]] = f[1:]
            return out
        def size(tok):
            return int(tok[:-1]) * 1024 * 1024 if tok.endswith("M") else int(tok, 0)
        spike, stock = rows(self.parts), rows(self.stock_parts)
        self.assertEqual(set(spike) - {"model"}, set(stock) - {"ota_1"})
        # Everything outside the two app-era slots is byte-identical,
        # so NVS, pairing and the frame library are untouched.
        for name in spike:
            if name in ("model", "ota_0"):
                continue
            self.assertEqual(spike[name], stock[name], name)
        # ota_0 grows by exactly the 512 KB the model slot gives up;
        # the pair still ends where prod_data begins.
        self.assertEqual(size(spike["ota_0"][3]), size(stock["ota_0"][3]) + 0x80000)
        self.assertEqual(spike["model"][0], "data")
        self.assertEqual(spike["model"][1], "0x42")
        self.assertEqual(int(spike["model"][2], 0),
                         int(stock["ota_0"][2], 0) + size(spike["ota_0"][3]))
        self.assertEqual(int(spike["model"][2], 0) + size(spike["model"][3]),
                         int(stock["prod_data"][2], 0))

    def test_gate_matches_hughs_scope(self):
        gate = self.spike[self.spike.index("static bool gate_open"):]
        gate = gate[:gate.index("\n}\n")]
        self.assertIn("muse_state_on_battery()", gate)
        self.assertIn("muse_state_standby()", gate)
        self.assertIn("muse_state_asleep()", gate)
        self.assertIn("muse_state_recording()", gate)
        self.assertIn("MUSE_MODE_IDLE", gate)
        # Battery and asleep both shut the gate before standby/idle
        # can open it: battery first, asleep ahead of the idle check.
        self.assertLess(gate.index("on_battery"), gate.index("standby()"))
        self.assertLess(gate.index("asleep()"), gate.index("MUSE_MODE_IDLE"))

    def test_commands_are_muse_and_hey_muse(self):
        # MN5Q8 English takes phoneme strings (multinet_g2p.py
        # output), not graphemes: muse -> "MYoZ", hey muse ->
        # "hd MYoZ". The grapheme API silently builds a nonsense
        # FST for this model (bench6: zero detections).
        self.assertIn('esp_mn_commands_phoneme_add(1, "muse", "MYoZ")', self.spike)
        self.assertIn('esp_mn_commands_phoneme_add(2, "hey muse", "hd MYoZ")',
                      self.spike)
        self.assertIn("esp_mn_commands_update()", self.spike)

    def test_memprobe_repeats_the_voice_note_allocation(self):
        self.assertIn("#define NOTE_SAMPLES (16000 * 15)", self.spike)
        self.assertIn("NOTE_SAMPLES * sizeof(int16_t)", self.spike)
        self.assertIn("MALLOC_CAP_SPIRAM", self.spike)

    def test_detector_stack_lives_in_psram(self):
        self.assertIn("xTaskCreateWithCaps", self.spike)

    def test_console_dispatch_is_spike_only(self):
        self.assertIn('#ifdef CONFIG_MUSE_WAKE_SPIKE\n    if (!strncmp(line, "wake.", 5))',
                      self.input_c)
        self.assertIn("muse_wakespike_command(line + 5)", self.input_c)

    def test_autostart_is_spike_only_and_creates_in_task(self):
        # Autostart fires at input start (the only deterministic
        # memory window, bench5's race), but creation itself runs
        # on a one-shot internal-stack task: esp_srmodel_init
        # freezes the caches, whose assert forbids a PSRAM caller
        # stack (bench6's reboot loop). The spike task's own stack
        # stays in PSRAM and it never calls do_init.
        self.assertIn('#ifdef CONFIG_MUSE_WAKE_SPIKE\n    muse_wakespike_autostart();',
                      self.input_c)
        header = read(MUSE, "muse_wakespike.h")
        self.assertIn("void muse_wakespike_autostart(void);", header)
        init_task = self.spike[self.spike.index("static void init_task"):]
        init_task = init_task[:init_task.index("\n}\n")]
        self.assertIn("do_init();", init_task)
        # No PSRAM ballast allocation: bench8 showed holding
        # memory stacks the boot's races against the product.
        self.assertNotIn("heap_caps_malloc(2600000", init_task)
        self.assertIn('xTaskCreateWithCaps(init_task, "wakeinit"', self.spike)
        self.assertIn("MALLOC_CAP_INTERNAL", self.spike)
        task = self.spike[self.spike.index("static void spike_task"):]
        task = task[:task.index("\n}\n")]
        self.assertNotIn("do_init", task)

    def test_standby_cadence_counters_are_spike_only(self):
        frames_c = read(MUSE, "muse_frames.c")
        frames_h = read(MUSE, "muse_frames.h")
        self.assertIn("muse_frames_spike_standby_stats", frames_h)
        self.assertIn("s_spike_sb_swaps", frames_c)
        self.assertIn("s_spike_sb_skips", frames_c)
        # Spike 2 (microWakeWord) shares the counters; the guard
        # names both spike switches and nothing else, so the
        # counters still exist only in bench builds.
        self.assertIn("#if defined(CONFIG_MUSE_WAKE_SPIKE) || "
                      "defined(CONFIG_MUSE_WAKE_SPIKE2)", frames_c)


class WakeSpike2(unittest.TestCase):
    """Wake-word spike 2 (bench only): microWakeWord tiny model.

    Same bench-only shape as spike 1 (own Kconfig switch default n,
    own overlay, console namespace the release dispatch never sees),
    with two deliberate differences the tests pin: the stock
    partition table stays (the 62,304 B model is embedded in the
    app), and the TFLite Micro dependency is rule-gated on the
    spike switch in idf_component.yml so release profiles never
    resolve it.
    """

    @classmethod
    def setUpClass(cls):
        cls.spike = read(MUSE, "muse_wakespike2.cpp")
        cls.cmake = read(MUSE, "CMakeLists.txt")
        cls.kconfig = read(MUSE, "Kconfig")
        cls.input_c = read(MUSE, "muse_input.c")
        cls.overlay = read(ROOT, "devices", "sdkconfig.muse-wakespike2")
        cls.yml = read(MUSE, "idf_component.yml")

    def test_compiled_only_under_the_spike2_switch(self):
        self.assertIn('if(CONFIG_MUSE_WAKE_SPIKE2)\n', self.cmake)
        self.assertIn('"muse_wakespike2.cpp"', self.cmake)
        # Requirements resolve before Kconfig, so the TFLite Micro
        # link also lives behind the switch, post-register.
        self.assertIn("idf_component_get_property(tflite_lib "
                      "espressif__esp-tflite-micro COMPONENT_LIB)", self.cmake)
        self.assertIn("target_link_libraries(${COMPONENT_LIB} PRIVATE "
                      "${tflite_lib})", self.cmake)
        m = re.search(r"config MUSE_WAKE_SPIKE2(.{0,400})", self.kconfig, re.S)
        self.assertIsNotNone(m)
        self.assertIn("default n", m.group(1))
        self.assertIn("depends on MUSE_BOARD_WAVESHARE_S3_175C", m.group(1))

    def test_overlay_keeps_stock_partitions(self):
        self.assertIn("CONFIG_MUSE_WAKE_SPIKE2=y", self.overlay)
        self.assertNotIn("PARTITION_TABLE", self.overlay)

    def test_tflite_dep_is_rule_gated_on_the_switch(self):
        self.assertIn("espressif/esp-tflite-micro", self.yml)
        # The rule keys off the always-defined string shadow, the
        # only kind of symbol the component manager can evaluate
        # in its pre-Kconfig pass (cf. MUSE_BOARD_ID).
        self.assertIn('$CONFIG{MUSE_WAKE_SPIKE2_DEP} == \\"y\\"', self.yml)
        self.assertIn("config MUSE_WAKE_SPIKE2_DEP", self.kconfig)

    def test_console_dispatch_and_autostart_are_spike2_only(self):
        self.assertIn('#ifdef CONFIG_MUSE_WAKE_SPIKE2\n'
                      '    if (!strncmp(line, "wake2.", 6))', self.input_c)
        self.assertIn("muse_wakespike2_command(line + 6)", self.input_c)
        self.assertIn('#ifdef CONFIG_MUSE_WAKE_SPIKE2\n'
                      '    muse_wakespike2_autostart();', self.input_c)

    def test_gate_matches_hughs_scope(self):
        gate = self.spike[self.spike.index("bool gate_open"):]
        gate = gate[:gate.index("\n}\n")]
        self.assertIn("muse_state_on_battery()", gate)
        self.assertIn("muse_state_standby()", gate)
        self.assertIn("muse_state_asleep()", gate)
        self.assertIn("muse_state_recording()", gate)
        self.assertIn("MUSE_MODE_IDLE", gate)
        self.assertLess(gate.index("on_battery"), gate.index("standby()"))
        self.assertLess(gate.index("asleep()"), gate.index("MUSE_MODE_IDLE"))

    def test_eval_fidelity_is_pinned(self):
        # The measured pipeline is eval_c's: pymicro-features
        # frontend config, per-stream fresh frontend + interpreter,
        # prob = raw/255. Pin the load-bearing pieces.
        self.assertIn("kFeatureScale = 0.0390625f", self.spike)
        self.assertIn("FrontendFreeStateContents", self.spike)
        self.assertIn("FrontendPopulateState", self.spike)
        self.assertIn("/ 255.0f", self.spike)
        self.assertIn("kWakeWordModelR2a", self.spike)
        # The streaming model's state lives in resource variables;
        # without them VAR_HANDLE's prepare fails at AllocateTensors.
        self.assertIn("MicroResourceVariables::Create", self.spike)
        # The frontend's PopulateState scratch must not land in
        # internal RAM: CMake renames malloc/calloc in the five
        # *_util.cc files to the active build's PSRAM wrappers —
        # since 1123o the shipped feature shares the pipeline, so
        # CMake picks the wrapper names by config.
        self.assertIn("malloc=${muse_wake_malloc_fn};calloc=${muse_wake_calloc_fn}", self.cmake)
        self.assertIn("set(muse_wake_malloc_fn muse_wake2_psram_malloc)", self.cmake)
        self.assertIn("set(muse_wake_calloc_fn muse_wake2_psram_calloc)", self.cmake)
        self.assertIn("muse_wake2_psram_malloc", self.spike)
        self.assertIn("muse_wake2_psram_calloc", self.spike)


if __name__ == "__main__":
    unittest.main()

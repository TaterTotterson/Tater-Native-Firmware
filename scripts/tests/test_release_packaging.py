"""Board-only releases must preserve every unaffected published artifact."""
import contextlib
import copy
import importlib.util
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch
import zlib

SCRIPTS = Path(__file__).resolve().parents[1]


def load(name):
    spec = importlib.util.spec_from_file_location(name, SCRIPTS / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


package = load("build_native_firmware_manifest")
notes = load("render_release_notes")
flasher = load("flash_native_satellite_usb")


class ReleasePackagingTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.boards = copy.deepcopy(package.BOARDS)
        self.blob = zlib.compress(b"tested DSP payload" * 100)
        self.old_manifest = {
            "schema": 1, "kind": "tater_native_satellite_firmware",
            "version": "native-0.7.0-r3", "devices": [],
        }
        self.old_latest = {
            "schema": 1, "kind": "tater_native_satellite_firmware_latest",
            "version": "native-0.7.0-r3", "boards": {},
        }
        for key, board in self.boards.items():
            board["header"] = self.root / f"{key}.h"
            revision = "-r4" if key == "satellite1" else "-r1" if key == "voicepe" else "-rev1" if key == "s3_box" else ""
            version = f"native-{key}-0.7.0{revision}"
            board["header"].write_text(f'#define TATER_FIRMWARE_VERSION "{version}"\n')
            build = self.root / ".pio" / "build" / board["build_dir"]
            build.mkdir(parents=True)
            # Unselected builds are deliberately absent: packaging may not need them.
            if key == "satellite1":
                self.ota = build / "firmware.bin"
                self.ota.write_bytes(b"native-satellite1-0.7.0-r4\0" + self.blob)
                (build / "firmware.factory.bin").write_bytes(b"factory" + self.ota.read_bytes())
            if "xmos_firmware" in board:
                xmos = board["xmos_firmware"]
                xmos["source"] = self.root / f"{key}-dsp.bin"
                xmos["source"].write_bytes(zlib.decompress(self.blob))
                if "embedded_asset" in xmos:
                    xmos["embedded_asset"] = self.root / f"{key}-dsp.zlib"
                    xmos["embedded_asset"].write_bytes(self.blob)
            version = f"native-{key}-0.7.0" + ("-r3" if key == "satellite1" else "")
            row = {
                "key": key, "label": board["label"], "firmware_version": version,
                "artifacts": {kind: {"path": f"https://example.test/old/{key}-{kind}.bin", "sha256": "a" * 64, "size_bytes": 128}
                              for kind in ("ota", "factory")},
                "extra_preserved_metadata": {"anything": [1, 2, 3]},
            }
            self.old_manifest["devices"].append(row)
            self.old_latest["boards"][key] = {"version": version, "manifest": "https://example.test/old/manifest.json", "label": board["label"]}
        self.patcher = patch.multiple(package, FIRMWARE_ROOT=self.root, LOCAL_RELEASE_ROOT=self.root / "assets", BOARDS=self.boards)
        self.patcher.start()
        self.addCleanup(self.patcher.stop)

    def invoke(self, board="satellite1", public=True, baseline=True):
        args = ["package", "--board", board, "--skip-build", "--release-dir", str(self.root / "release")]
        if public:
            tag = package.read_version(self.boards[board]) if board != "all" else "native-0.7.0"
            args += ["--release-repo", "owner/repo", "--release-tag", tag]
        if baseline:
            for name, data in (("latest", self.old_latest), ("manifest", self.old_manifest)):
                path = self.root / f"old-{name}.json"
                path.write_text(json.dumps(data))
                args += [f"--previous-{name}", str(path)]
        with patch.object(sys, "argv", args), contextlib.redirect_stdout(io.StringIO()):
            return package.main()

    def test_sat1_only_keeps_other_boards_exactly_and_needs_no_other_builds(self):
        self.assertEqual(self.invoke(), 0)
        release = self.root / "release"
        manifest = json.loads(next(release.glob("*-manifest.json")).read_text())
        latest = json.loads((release / "latest.json").read_text())
        self.assertEqual(manifest["updated_boards"], ["satellite1"])
        self.assertEqual(len(manifest["devices"]), len(self.boards))
        self.assertEqual(len(list(release.glob("*.bin"))), 2)
        rows = {row["key"]: row for row in manifest["devices"]}
        for row in self.old_manifest["devices"]:
            key = row["key"]
            if key != "satellite1":
                self.assertEqual(rows[key], row)
                self.assertEqual(latest["boards"][key], self.old_latest["boards"][key])
        sat1 = rows["satellite1"]
        self.assertEqual(sat1["firmware_version"], "native-satellite1-0.7.0-r4")
        self.assertIn("/native-satellite1-0.7.0-r4/", sat1["artifacts"]["ota"]["path"])
        self.assertEqual(sat1["artifacts"]["ota"]["sha256"], package.sha256(self.ota))
        # The USB consumer follows the top-level combined manifest, not boards[].
        with patch.object(flasher, "read_json_url", return_value=manifest):
            loaded, _ = flasher.load_manifest("", latest_file=str(release / "latest.json"))
        for key, row in rows.items():
            self.assertEqual(flasher.find_factory_artifact(loaded, key), row["artifacts"]["factory"])
        with patch.object(notes, "RELEASE_HIGHLIGHTS_PATH", self.root / "none"), patch.object(sys, "argv", ["notes", str(next(release.glob("*-manifest.json"))), str(release / "notes.md")]):
            notes.main()
        rendered = (release / "notes.md").read_text()
        self.assertIn("# Satellite1 Firmware 0.7.0-r4", rendered)
        self.assertIn("Updates only Satellite1", rendered)
        self.assertNotIn("one shared native firmware version", rendered)
        self.assertEqual(rendered.count("| `ota` |"), 1)
        self.assertIn("native-voicepe-0.7.0", rendered)

    def test_public_single_board_requires_previous_index(self):
        with self.assertRaisesRegex(SystemExit, "requires the previous"):
            self.invoke(baseline=False)

    def test_s3_box_revision_keeps_all_other_published_artifacts(self):
        board = self.boards["s3_box"]
        build = self.root / ".pio" / "build" / board["build_dir"]
        version = package.read_version(board)
        (build / "firmware.bin").write_bytes(version.encode() + b"\0app")
        (build / "firmware.factory.bin").write_bytes(b"factory")
        self.assertGreater(package.version_key(version), package.version_key("native-s3-box-0.7.0"))
        self.assertEqual(self.invoke(board="s3_box"), 0)
        release = self.root / "release"
        manifest_path = next(release.glob("*-manifest.json"))
        manifest = json.loads(manifest_path.read_text())
        latest = json.loads((release / "latest.json").read_text())
        self.assertEqual(manifest["updated_boards"], ["s3_box"])
        self.assertEqual(latest["version"], "native-s3_box-0.7.0-rev1")
        self.assertEqual(len(list(release.glob("*.bin"))), 2)
        rows = {row["key"]: row for row in manifest["devices"]}
        for old in self.old_manifest["devices"]:
            key = old["key"]
            if key != "s3_box":
                self.assertEqual(rows[key], old)
                self.assertEqual(latest["boards"][key], self.old_latest["boards"][key])
        self.assertIn(f"/{version}/", rows["s3_box"]["artifacts"]["ota"]["path"])
        with patch.object(notes, "RELEASE_HIGHLIGHTS_PATH", self.root / "none"), patch.object(sys, "argv", ["notes", str(manifest_path), str(release / "notes.md")]):
            notes.main()
        rendered = (release / "notes.md").read_text()
        self.assertIn("Firmware 0.7.0-rev1", rendered)
        self.assertIn("Updates only ESP32-S3-BOX-3", rendered)
        self.assertEqual(rendered.count("| `ota` |"), 1)

    def test_local_single_board_remains_supported(self):
        self.assertEqual(self.invoke(public=False, baseline=False), 0)

    def test_all_boards_still_package_without_baseline(self):
        for key, board in self.boards.items():
            if key != "satellite1":
                build = self.root / ".pio" / "build" / board["build_dir"]
                payload = self.blob if "embedded_asset" in board.get("xmos_firmware", {}) else b"app"
                (build / "firmware.bin").write_bytes(package.read_version(board).encode() + b"\0" + payload)
                (build / "firmware.factory.bin").write_bytes(b"factory")
        self.assertEqual(self.invoke(board="all", baseline=False), 0)
        self.assertEqual(len(list((self.root / "release").glob("*.bin"))), 2 * len(self.boards))

    def test_atom_uses_esp32_and_its_smaller_ota_slots(self):
        board = self.boards["atom_echo"]
        build = self.root / ".pio" / "build" / board["build_dir"]
        (build / "firmware.bin").write_bytes(package.read_version(board).encode() + b"\0")
        (build / "firmware.factory.bin").write_bytes(b"factory")
        self.assertEqual(self.invoke(board="atom_echo", public=False, baseline=False), 0)
        manifest = json.loads(next((self.root / "release").glob("*-manifest.json")).read_text())
        atom = manifest["devices"][0]
        self.assertEqual(atom["flash_size"], "4MB")
        self.assertEqual(atom["chip_family"], "ESP32")
        self.assertEqual(flasher.normalize_board_key("m5stack-atom-echo"), "atom_echo")
        self.assertEqual(flasher.infer_local_flash_size(build / "firmware.bin"), "4MB")
        self.assertEqual(flasher.parse_offsets("all", "4MB"), ["0x10000", "0x1d0000"])
        (build / "firmware.bin").write_bytes(b"x" * (board["app_slot_size"] + 1))
        with self.assertRaisesRegex(SystemExit, "application slot"):
            self.invoke(board="atom_echo", public=False, baseline=False)

    def test_existing_board_release_can_preserve_baseline_before_first_atom_release(self):
        self.old_manifest["devices"] = [row for row in self.old_manifest["devices"] if row["key"] != "atom_echo"]
        del self.old_latest["boards"]["atom_echo"]
        self.assertEqual(self.invoke(), 0)
        latest = json.loads((self.root / "release/latest.json").read_text())
        self.assertNotIn("atom_echo", latest["boards"])
        self.assertEqual(len(latest["boards"]), len(self.boards) - 1)

    def test_refuses_missing_or_corrupt_unaffected_board(self):
        cases = ("missing", "duplicate", "index_version", "release_version", "relative_url", "invalid_size", "missing_artifacts")
        for case in cases:
            with self.subTest(case=case):
                manifest, latest = copy.deepcopy(self.old_manifest), copy.deepcopy(self.old_latest)
                row = next(row for row in manifest["devices"] if row["key"] != "satellite1")
                if case == "missing":
                    manifest["devices"].remove(row)
                elif case == "duplicate":
                    manifest["devices"].append(copy.deepcopy(row))
                elif case == "index_version":
                    latest["boards"][row["key"]]["version"] = "wrong"
                elif case == "release_version":
                    latest["version"] = "wrong"
                elif case == "relative_url":
                    row["artifacts"]["ota"]["path"] = "old.bin"
                elif case == "invalid_size":
                    row["artifacts"]["ota"]["size_bytes"] = "bad"
                else:
                    row["artifacts"] = None
                with self.assertRaises(SystemExit):
                    package.carry_forward(manifest, latest, {"satellite1"})

    def test_refuses_wrong_embedded_dsp_or_oversized_ota(self):
        self.ota.write_bytes(b"native-satellite1-0.7.0-r4\0wrong DSP")
        with self.assertRaisesRegex(SystemExit, "embedded XMOS"):
            self.invoke()
        self.ota.write_bytes(b"x" * (0x300000 + 1))
        with self.assertRaisesRegex(SystemExit, "application slot"):
            self.invoke()

    def test_refuses_stale_native_version(self):
        self.ota.write_bytes(b"native-satellite1-0.7.0-r3\0" + self.blob)
        with self.assertRaisesRegex(SystemExit, "board firmware version"):
            self.invoke()

    def test_voicepe_requires_the_matching_embedded_dsp(self):
        board = self.boards["voicepe"]
        build = self.root / ".pio" / "build" / board["build_dir"]
        prefix = package.read_version(board).encode() + b"\0"
        (build / "firmware.factory.bin").write_bytes(b"factory")
        (build / "firmware.bin").write_bytes(prefix + b"old Voice PE DSP")
        with self.assertRaisesRegex(SystemExit, "Voice PE's embedded XMOS"):
            self.invoke(board="voicepe", public=False, baseline=False)
        (build / "firmware.bin").write_bytes(prefix + self.blob)
        self.assertEqual(self.invoke(board="voicepe", public=False, baseline=False), 0)

    def test_voicepe_only_keeps_sat1_r4_and_all_other_published_artifacts(self):
        for row in self.old_manifest["devices"]:
            if row["key"] == "satellite1":
                row["firmware_version"] = "native-satellite1-0.7.0-r4"
                self.old_latest["boards"]["satellite1"]["version"] = row["firmware_version"]
        for key, board in self.boards.items():
            build = self.root / ".pio" / "build" / board["build_dir"]
            if key == "voicepe":
                (build / "firmware.bin").write_bytes(package.read_version(board).encode() + b"\0" + self.blob)
                (build / "firmware.factory.bin").write_bytes(b"factory")
            else:
                for path in build.glob("*.bin"):
                    path.unlink()
        self.assertEqual(self.invoke(board="voicepe"), 0)
        release = self.root / "release"
        manifest_path = next(release.glob("*-manifest.json"))
        manifest = json.loads(manifest_path.read_text())
        latest = json.loads((release / "latest.json").read_text())
        self.assertEqual(manifest["updated_boards"], ["voicepe"])
        self.assertEqual(latest["version"], "native-voicepe-0.7.0-r1")
        self.assertEqual(len(list(release.glob("*.bin"))), 2)
        rows = {row["key"]: row for row in manifest["devices"]}
        for old in self.old_manifest["devices"]:
            key = old["key"]
            if key != "voicepe":
                self.assertEqual(rows[key], old)
                self.assertEqual(latest["boards"][key], self.old_latest["boards"][key])
        self.assertEqual(rows["voicepe"]["firmware_version"], "native-voicepe-0.7.0-r1")
        self.assertIn("/native-voicepe-0.7.0-r1/", rows["voicepe"]["artifacts"]["ota"]["path"])
        with patch.object(notes, "RELEASE_HIGHLIGHTS_PATH", self.root / "none"), patch.object(sys, "argv", ["notes", str(manifest_path), str(release / "notes.md")]):
            notes.main()
        rendered = (release / "notes.md").read_text()
        self.assertIn("# Voice PE Firmware 0.7.0-r1", rendered)
        self.assertIn("Updates only Voice PE", rendered)
        self.assertIn("native-satellite1-0.7.0-r4", rendered)
        self.assertEqual(rendered.count("| `ota` |"), 1)


if __name__ == "__main__":
    unittest.main()

import hashlib
import json
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
import site_builder  # noqa: E402

BOARD = {"id": "b1", "name": "Board", "description": "d", "port": "p", "chip": "ESP32-S3", "release": True}


class SiteTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)
        self.web = self.dir / "web"
        self.web.mkdir()
        (self.web / "index.html").write_text("page")
        self.release = self.dir / "release"
        self.release.mkdir()
        lines = []
        for kind in ("factory", "ota"):
            name = f"maker-uplink-b1-{kind}.bin"
            (self.release / name).write_bytes(kind.encode())
            lines.append(f"{hashlib.sha256(kind.encode()).hexdigest()}  {name}")
        (self.release / "SHA256SUMS").write_text("\n".join(lines) + "\n")
        self.out = self.dir / "out"

    def build(self, **kw):
        site_builder.build(self.out, web=self.web, boards=[BOARD], **kw)

    def test_without_a_release_the_page_offers_nothing(self):
        self.build()
        self.assertEqual(json.loads((self.out / "release.json").read_text()), {"version": None, "boards": []})
        self.assertFalse((self.out / "firmware").exists())

    def test_the_manifest_serves_installer_and_updates(self):
        self.build(release=self.release, version="1.2.3")
        folder = self.out / "firmware" / "b1"
        manifest = json.loads((folder / "manifest.json").read_text())
        self.assertEqual(manifest["version"], "1.2.3")
        entry = manifest["builds"][0]
        self.assertEqual(entry["chipFamily"], "ESP32-S3")
        self.assertEqual((folder / entry["parts"][0]["path"]).read_bytes(), b"factory")
        self.assertEqual((folder / entry["ota"]["path"]).read_bytes(), b"ota")
        self.assertEqual(entry["ota"]["md5"], hashlib.md5(b"ota").hexdigest())

    def test_a_changed_file_stops_the_build(self):
        (self.release / "maker-uplink-b1-ota.bin").write_bytes(b"other")
        with self.assertRaises(SystemExit):
            self.build(release=self.release, version="1.2.3")


class RepositoryTest(unittest.TestCase):
    def test_every_board_has_a_config_and_the_other_way_round(self):
        boards = {b["id"] for b in json.loads((ROOT / "boards" / "boards.json").read_text())}
        self.assertEqual(boards, {p.stem for p in (ROOT / "boards").glob("*.yaml") if p.stem != "secrets"})

    def test_no_wifi_details_in_the_firmware_configs(self):
        for path in [*(ROOT / "boards").glob("*.yaml"), *(ROOT / "firmware").glob("*.yaml")]:
            if path.name == "secrets.yaml":
                continue
            text = path.read_text()
            for word in ("!secret", "networks:", "password:"):
                self.assertNotIn(word, text, path.name)

    def test_public_text_has_no_em_dash(self):
        files = [ROOT / "README.md", *(ROOT / "web").glob("*.html"), *(ROOT / "release-notes").glob("*.md")]
        for path in files:
            self.assertNotIn("—", path.read_text(), path.name)

    def test_amazon_links_carry_the_tag_and_are_marked(self):
        for line in (ROOT / "README.md").read_text().splitlines():
            if "amazon.de/" in line:
                self.assertIn("?tag=liinpi-21", line)
            if "amazon.de/" in line or "amzn.to/" in line or "amzn.eu/" in line:
                self.assertIn("(ad)", line)


if __name__ == "__main__":
    unittest.main()

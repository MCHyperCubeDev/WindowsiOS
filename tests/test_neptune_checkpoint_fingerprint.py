import importlib.util
from pathlib import Path
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "scripts/neptune_checkpoint_fingerprint.py"
spec = importlib.util.spec_from_file_location("neptune_fingerprint", SCRIPT)
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class FingerprintTest(unittest.TestCase):
    def test_protocol_backend_and_build_contract(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            source = root / "renderer"
            neptune = source / "src/neptune"
            neptune.mkdir(parents=True)
            (source / "server").mkdir()
            header = neptune / "npt_creation.h"
            header.write_text("contract v1", encoding="utf-8")
            library = root / "lib"
            library.mkdir()
            for name in module.BACKENDS:
                (library / name).write_bytes(name.encode())
            cross_file = root / "cross.ini"
            cross_file.write_text("arm64", encoding="utf-8")
            capture = lambda api=28: module.fingerprint(source, library, api, cross_file)
            original = capture()
            self.assertGreater(original, 0)
            self.assertEqual(original, capture())
            (source / "ignored.log").write_text("mtime/diagnostic changes", encoding="utf-8")
            self.assertEqual(original, capture())
            header.write_text("contract v2", encoding="utf-8")
            self.assertNotEqual(original, capture())
            header.write_text("contract v1", encoding="utf-8")
            self.assertEqual(original, capture())
            self.assertNotEqual(original, capture(29))
            cross_file.write_text("arm64 changed compiler", encoding="utf-8")
            self.assertNotEqual(original, capture())
            cross_file.write_text("arm64", encoding="utf-8")
            backend = library / module.BACKENDS[0]
            backend.write_bytes(b"different backend ABI")
            self.assertNotEqual(original, capture())
            backend.unlink()
            with self.assertRaises(FileNotFoundError):
                capture()


if __name__ == "__main__":
    unittest.main()

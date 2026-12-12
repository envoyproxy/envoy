import ast
import io
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from tools.extensions.security_profile import generate, main, required_extensions


class SecurityProfileTest(unittest.TestCase):
    def setUp(self):
        self.metadata = {
            "a": {"security_posture": "robust_to_untrusted_downstream_and_upstream"},
            "b": {"security_posture": "robust_to_untrusted_downstream"},
            "c": {"security_posture": "requires_trusted_downstream_and_upstream"},
            "d": {"security_posture": "data_plane_agnostic"},
            "e": {"security_posture": "unknown"},
            "f": {"security_posture": "future_category"},
            "g": {},
        }

    def select(self, entries, profile="both"):
        config = f"EXTENSIONS = {entries!r}\nLEGACY_ALWAYSLINK = 1\n"
        result = generate(config, self.metadata, profile, {})
        self.assertTrue(result.endswith("LEGACY_ALWAYSLINK = 1\n"))
        self.assertEqual(generate(result, self.metadata, profile, {}), result)
        return ast.literal_eval(ast.parse(result).body[0].value)

    def test_profiles(self):
        entries = {name: f"//test:{name}" for name in "abcdefgh"}
        self.assertEqual(set(self.select(entries)), set("ad"))
        self.assertEqual(set(self.select(entries, "downstream")), set("abd"))

    def test_shared_target(self):
        entries = {"a": "//test:a", "b": "//test:a", "d": "//test:d"}
        self.assertEqual(self.select(entries), {"d": "//test:d"})
        self.assertEqual(self.select(entries, "downstream"), entries)

    def test_required(self):
        required = required_extensions("_required_extensions = {'b': '//test:b'}")
        config = "EXTENSIONS = {'a': '//test:a'}"
        with self.assertRaisesRegex(ValueError, "Required extension b"):
            generate(config, self.metadata, "both", required)
        self.assertIn(
            "//test:a", generate(config, self.metadata, "downstream", required)
        )
        with self.assertRaises(ValueError):
            required_extensions("OTHER = {}")

    def test_output(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            output = root / "result.bzl"
            (root / "extensions_build_config.bzl").write_text(
                "EXTENSIONS = {'a': '//:a'}"
            )
            (root / "extensions_metadata.yaml").write_text(
                "a: {security_posture: robust_to_untrusted_downstream}"
            )
            (root / "all_extensions.bzl").write_text(
                "_required_extensions = {'a': '//:a'}"
            )
            args = ["profile", "--profile", "both", temp, str(output)]
            with (
                mock.patch("sys.argv", args),
                mock.patch("sys.stderr", new_callable=io.StringIO) as err,
            ):
                with self.assertRaises(SystemExit):
                    main()
                self.assertIn("Required extension a", err.getvalue())
                self.assertFalse(output.exists())
                args[2] = "downstream"
                main()
                self.assertIn("//:a", output.read_text())
                with self.assertRaises(FileExistsError):
                    main()

    def test_invalid_config(self):
        for config in (
            "OTHER = {}",
            "EXTENSIONS = []",
            "EXTENSIONS = {}",
            "EXTENSIONS = {'a': 'one', 'a': 'two'}",
            "EXTENSIONS = {'a': 1}",
            "EXTENSIONS = {'c': 'excluded'}",
            "EXTENSIONS = {'a': 'one'}\nEXTENSIONS.update({})",
            "EXTENSIONS = {}\nEXTENSIONS = {'a': 'one'}",
        ):
            with (
                self.subTest(config=config),
                self.assertRaises((ValueError, TypeError)),
            ):
                generate(config, self.metadata, "both", {})


if __name__ == "__main__":
    unittest.main()

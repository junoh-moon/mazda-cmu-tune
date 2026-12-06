import pathlib
import re
import unittest

SRC = pathlib.Path(__file__).resolve().parents[2] / "src"


class RemovedProtectionTests(unittest.TestCase):
    """Protections removed for v1.6.14 (private/research/aadr-guards-20261206/NOTES.md:
    93 lag-guard firings in 52 h of driving, 25 of them withdrawing BETA in a tunnel,
    none protecting the driver). Old trace rows stay readable by the analyzers; the
    product must not write or act on them again."""

    def product_sources(self):
        for path in sorted(SRC.rglob("*")):
            if path.suffix in (".c", ".cpp", ".h"):
                yield path, path.read_text(errors="replace")

    def test_no_journal_lag_guard(self):
        offenders = []
        for path, text in self.product_sources():
            for number, line in enumerate(text.splitlines(), 1):
                code = line.split("//")[0]
                if re.search(r"beta_journal_lag|journal_lag_guard|\bjournal_current\b|JOURNAL_LAG_LIMIT_NS|journal_lagging",
                             code):
                    offenders.append("%s:%d: %s" % (path.relative_to(SRC.parent), number, line.strip()))
        self.assertEqual(offenders, [], "the journal lag guard is removed; the writer's 250 ms flush stays")

    def test_writer_age_flush_kept(self):
        text = (SRC / "runtime" / "runtime.cpp").read_text()
        self.assertIn("JOURNAL_FLUSH_MAX_AGE_NS=250000000ULL", text)


if __name__ == "__main__":
    unittest.main()

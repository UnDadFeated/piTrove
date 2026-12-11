"""Verify that installer updates preserve private and unrecognized config entries."""
from pathlib import Path
import stat
import subprocess
import sys
import tempfile


with tempfile.TemporaryDirectory(prefix="pitrove-config-merge-") as temporary:
    source = Path(temporary) / "config.toml"
    source.write_text(
        '[slideshow]\nbrightness_auto = 1\nbrightness_auto_min = 65\n'
        '[remote]\napi_key = "fixture-key"\n'
        '[mqtt]\npass = "fixture-secret # still inside the string"\n'
        '[future_section]\nfuture_setting = ["first", "second"]\n',
        encoding="utf-8",
    )
    source.chmod(0o644)
    command = [sys.executable, "scripts/merge_config.py", "src/config.toml", str(source)]
    subprocess.run(command, check=True)
    assert stat.S_IMODE(source.stat().st_mode) == 0o600
    result = source.read_text(encoding="utf-8")
    assert 'api_key = "fixture-key"' in result
    assert 'pass = "fixture-secret # still inside the string"' in result
    assert '[future_section]\nfuture_setting = ["first", "second"]' in result
    assert '[brightness]\nauto = 1\nauto_min = 65' in result
    assert '[infopanels]' in result
    subprocess.run(command, check=True)
    assert source.read_text(encoding="utf-8") == result
    assert list(Path(temporary).iterdir()) == [source]
# Multiline arrays, repeated sections, and [news] local_query preservation.
with tempfile.TemporaryDirectory(prefix="pitrove-config-merge-ml-") as temporary:
    source = Path(temporary) / "config.toml"
    source.write_text(
        '[news]\nlocal_query = "95624"\nblacklist = [\n  "a.com",\n  "b.com"\n]\n'
        '[news]\nscroll_speed = 42\n',
        encoding="utf-8",
    )
    sys.path.insert(0, "scripts")
    from merge_config import merge_configs
    assert merge_configs("src/config.toml", source, source, {"news": {"blacklist": '["c.com"]'}})
    merged = source.read_text(encoding="utf-8")
    assert 'local_query = "95624"' in merged
    assert 'scroll_speed = 42' in merged
    assert 'blacklist = ["c.com"]' in merged
    assert '"a.com"' not in merged and '"b.com"' not in merged
    assert merged.count("[news]") == 1

# The first line of an array alone would leave the rest of the config inside it.
with tempfile.TemporaryDirectory(prefix="pitrove-array-default-") as temporary:
    template = Path(temporary) / "defaults.toml"
    source = Path(temporary) / "existing.toml"
    array = 'blacklist = [\n  "example.org", # ] ignored\n  "example.net"\n]\n'
    template.write_text("[news]\n" + array + "scroll_speed = 25\n", encoding="utf-8")
    source.write_text("[news]\nscroll_speed = 50\n", encoding="utf-8")
    for _ in range(2):
        assert merge_configs(template, source, source)
        assert source.read_text(encoding="utf-8") == "[news]\nscroll_speed = 50\n" + array

# Compile every embedded Python block inside install.sh and scripts/update.sh.
import re
for script_path in ("install.sh", "scripts/update.sh"):
    text = Path(script_path).read_text(encoding="utf-8")
    for m in re.finditer(r"python3[^\n]*<<'([A-Z_]+)'\n(.*?)\n\1\b", text, re.S):
        compile(m.group(2), f"{script_path}:{m.group(1)}", "exec")
    for m in re.finditer(r"python3\s+-c\s+'([^']+)'", text, re.S):
        compile(m.group(1), f"{script_path}:inline", "exec")

print("config merge preserved private settings, multiline arrays, unknown sections, and embedded installer python")

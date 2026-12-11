#!/usr/bin/env python3
import os
from pathlib import Path
import re
import sys
import tempfile


SECTION = re.compile(r"^\s*\[([^\[\]]+)\]\s*(?:[#;].*)?$")
SETTING = re.compile(r"^\s*([a-zA-Z0-9_]+)\s*=")


def _array_bracket_delta(text):
    delta = 0
    in_quote = None
    escaped = False
    for ch in text:
        if in_quote:
            if in_quote == '"' and not escaped and ch == '\\':
                escaped = True
                continue
            if not escaped and ch == in_quote:
                in_quote = None
            escaped = False
            continue
        if ch in ('"', "'"):
            in_quote = ch
        elif ch in ('#', ';'):
            break
        elif ch == '[':
            delta += 1
        elif ch == ']':
            delta -= 1
    return delta


def _span_end(lines, start_index):
    value_part = lines[start_index].split("=", 1)[1]
    depth = _array_bracket_delta(value_part)
    end = start_index
    while depth > 0 and end + 1 < len(lines):
        end += 1
        depth += _array_bracket_delta(lines[end])
    return end


def split_sections(text, allow_repeated=False):
    sections = {"": []}
    current = ""
    in_array_depth = 0
    for line in text.splitlines(keepends=True):
        norm = line if line.endswith("\n") else line + "\n"
        if in_array_depth > 0:
            sections[current].append(norm)
            in_array_depth = max(0, in_array_depth + _array_bracket_delta(line))
            continue
        header = SECTION.match(line)
        if header:
            current = header[1].strip()
            if current in sections:
                if not allow_repeated:
                    raise ValueError(f"Repeated config section [{current}]")
                continue
            sections[current] = [norm]
            continue
        if SETTING.match(line):
            in_array_depth = max(0, _array_bracket_delta(line.split("=", 1)[1]))
        sections[current].append(norm)
    return sections


def _insert_before_trailing_blanks(lines, line):
    index = len(lines)
    while index > 0 and not lines[index - 1].strip():
        index -= 1
    lines.insert(index, line)


def _fsync_dir(directory):
    try:
        flags = os.O_RDONLY | getattr(os, "O_DIRECTORY", 0)
        dir_fd = os.open(directory, flags)
        try:
            os.fsync(dir_fd)
        finally:
            os.close(dir_fd)
    except OSError:
        pass


def merge_configs(template_path, user_path, output_path, overrides=None):
    temporary = None
    try:
        template = split_sections(Path(template_path).read_text(encoding="utf-8"))
        source = Path(user_path)
        original = source.stat() if source.exists() else None
        user = split_sections(source.read_text(encoding="utf-8"), allow_repeated=True) if original else {}
        overrides = overrides or {}

        # Legacy files wrote these settings under [slideshow].
        # Keep their values before adding the canonical defaults.
        slideshow = {
            match[1]: line.split("=", 1)[1].strip()
            for line in user.get("slideshow", ())
            if (match := SETTING.match(line))
        }
        legacy_brightness = {
            key: slideshow["brightness_" + key]
            for key in ("auto", "auto_min", "auto_max")
            if "brightness_" + key in slideshow
        }

        for section, defaults in template.items():
            values = overrides.get(section, {})
            is_new_section = section not in user
            if is_new_section:
                # Preserve template comments and ordering for newly added sections.
                lines = defaults.copy()
                user[section] = lines
            else:
                lines = user[section]
            found = set()
            index = 0
            while index < len(lines):
                line = lines[index]
                if match := SETTING.match(line):
                    end = _span_end(lines, index)
                    key = match[1]
                    found.add(key)
                    if key in values:
                        lines[index:end + 1] = [f"{key} = {values[key]}\n"]
                    elif is_new_section and section == "brightness" and key in legacy_brightness:
                        lines[index:end + 1] = [f"{key} = {legacy_brightness[key]}\n"]
                    else:
                        index = end
                index += 1
            if not is_new_section:
                index = 0
                while index < len(defaults):
                    line = defaults[index]
                    match = SETTING.match(line)
                    if not match:
                        index += 1
                        continue
                    end = _span_end(defaults, index)
                    setting = "".join(defaults[index:end + 1])
                    index = end + 1
                    key = match[1]
                    if key in found:
                        continue
                    found.add(key)
                    if key in values:
                        setting = f"{key} = {values[key]}\n"
                    elif section == "brightness" and key in legacy_brightness:
                        setting = f"{key} = {legacy_brightness[key]}\n"
                    _insert_before_trailing_blanks(lines, setting)
            for key, value in values.items():
                if key not in found:
                    _insert_before_trailing_blanks(lines, f"{key} = {value}\n")

        for section, values in overrides.items():
            if section in template:
                continue
            lines = user.setdefault(section, [f"[{section}]\n"] if section else [])
            found = set()
            index = 0
            while index < len(lines):
                line = lines[index]
                if match := SETTING.match(line):
                    end = _span_end(lines, index)
                    key = match[1]
                    found.add(key)
                    if key in values:
                        lines[index:end + 1] = [f"{key} = {values[key]}\n"]
                    else:
                        index = end
                index += 1
            for key, value in values.items():
                if key not in found:
                    _insert_before_trailing_blanks(lines, f"{key} = {value}\n")

        destination = Path(output_path)
        with tempfile.NamedTemporaryFile(
            mode="w", encoding="utf-8", dir=destination.parent,
            prefix=f".{destination.name}.", delete=False,
        ) as output:
            temporary = output.name
            if original and os.geteuid() == 0:
                os.fchown(output.fileno(), original.st_uid, original.st_gid)
            previous_blank = True
            for section, lines in user.items():
                if section and not previous_blank:
                    output.write("\n")
                output.writelines(lines)
                if lines:
                    previous_blank = not lines[-1].strip()
            output.flush()
            os.fsync(output.fileno())
        os.replace(temporary, destination)
        temporary = None
        _fsync_dir(destination.parent)
        return True
    except (OSError, UnicodeError, ValueError) as error:
        print(f"Config merge failed: {error}", file=sys.stderr)
        return False
    finally:
        if temporary is not None:
            Path(temporary).unlink(missing_ok=True)


if __name__ == "__main__":
    if len(sys.argv) not in (3, 4):
        sys.exit("Usage: merge_config.py TEMPLATE USER [OUTPUT]")
    sys.exit(0 if merge_configs(*sys.argv[1:3], sys.argv[-1]) else 1)

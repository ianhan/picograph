#!/usr/bin/env python3
"""Exercise production dirty versions and frame/page lifecycle without USB."""

import os
from pathlib import Path
import subprocess
import tempfile


METHODS = (
    "reset", "request_dirty", "set_content_dirty", "take_content_dirty", "take_full_render_dirty",
    "next_dirty_version", "mark_line_dirty_with_version", "mark_line_dirty", "mark_line_range_dirty",
    "line_dirty_version", "is_line_dirty", "clear_line_dirty", "invalidate_page_hashes",
    "invalidate_line_hashes", "page_is_current", "next_content_generation", "clone_page",
    "current_clone_source", "valid_clone_source_available", "ensure_draw_page_ready_for_partial",
    "choose_next_draw_page", "queue_frame", "present_pending", "set_draw_base",
    "should_skip_line", "publish_frame",
)


def method(source, name):
    declaration = "DloDirtyDisplay::" + name
    suffix = "(" if declaration + "(" in source else ")"
    found = source.index(declaration + suffix)
    start = source.rfind("\n", 0, found) + 1
    opening = source.index("{", found)
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end] + "\n"


def main():
    root = Path(__file__).resolve().parents[1]
    source = (root / "src/modules/dlodirty.cpp").read_text()
    with tempfile.TemporaryDirectory(prefix="display-dirty-tests-") as tmp:
        scratch = Path(tmp)
        (scratch / "display_dirty_under_test.h").write_text(
            "\n".join(method(source, name) for name in METHODS))
        executable = scratch / "display-dirty"
        subprocess.run([
            os.environ.get("CXX", "c++"), "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=undefined", "-fno-sanitize-recover=all",
            "-I", str(scratch), "-I", str(root / "src"), "-I", str(root / "lib/gc/src"),
            str(root / "tests/test_display_dirty.cpp"), "-o", str(executable),
        ], check=True)
        subprocess.run([str(executable)], check=True, timeout=30)


if __name__ == "__main__":
    main()

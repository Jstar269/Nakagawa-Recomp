# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Source-shape gates for the finite #15 native bulk/parser slice.

The production HLE/fast-path implementations are exercised by the native
selftests and exact-main runtime routes; these assertions keep the reviewed
whole-span preflight from regressing when generated code is regenerated.
"""

from pathlib import Path
import re
import unittest
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))

import codegen_hst_stubs  # noqa: E402
import hle_sources  # noqa: E402


ROOT = Path(__file__).resolve().parent.parent


def _body(text: str, name: str) -> str:
    match = re.search(rf"\b{re.escape(name)}\s*\([^)]*\)\s*\{{", text)
    if not match:
        raise AssertionError(f"function {name} not found")
    start = match.end() - 1
    depth = 0
    for pos in range(start, len(text)):
        if text[pos] == "{":
            depth += 1
        elif text[pos] == "}":
            depth -= 1
            if depth == 0:
                return text[start:pos + 1]
    raise AssertionError(f"function {name} has no closing brace")


def _range(text: str, name: str) -> tuple[int, int]:
    body = _body(text, name)
    start = text.find(body)
    return start, start + len(body)


_DIRECTIVE = re.compile(r"^\s*#\s*(\w+)")

# Every form of a raw guest host pointer: the checked SR_HOST, the unchecked SR_HOST_LINEAR
# (recomp.h: g_mem plus the physical offset, no range test) and plain g_mem arithmetic or
# indexing. A bare g_mem test such as ``!g_mem`` forms no pointer and is not counted.
_GUEST_HOST_POINTER = re.compile(r"\bSR_HOST(?:_LINEAR)?\s*\(|\bg_mem\s*[+\[]")


def _blank_vram_decoder_cli(text: str) -> str:
    """``text`` with each ``#ifdef SR_GE_VRAM_DECODER_CLI`` branch blanked, line for line.

    Only the CLI branch goes: an ``#else`` or ``#elif`` at its own depth starts the production
    branch, which stays in the census. The directive lines themselves are blanked.
    """
    lines = text.split(chr(10))
    depth = 0
    blanking = False
    for index, line in enumerate(lines):
        directive = _DIRECTIVE.match(line)
        word = directive.group(1) if directive else ""
        if depth == 0:
            if line.strip() == "#ifdef SR_GE_VRAM_DECODER_CLI":
                depth, blanking = 1, True
                lines[index] = ""
            continue
        if word in ("if", "ifdef", "ifndef"):
            depth += 1
        elif word == "endif":
            depth -= 1
            if depth == 0:
                blanking = False
                lines[index] = ""
                continue
        elif depth == 1 and word in ("else", "elif"):
            blanking = False
            lines[index] = ""
            continue
        if blanking:
            lines[index] = ""
    return chr(10).join(lines)


class TestGuestSpanRouting(unittest.TestCase):
    def test_no_generated_body_calls_the_bulk_helpers_and_they_keep_their_span_checks(self) -> None:
        # The native memcpy/memset stub bodies were retired under #363: no generated body
        # calls the bulk helpers now, and none may form a host pointer of its own instead. The
        # span helpers in codegen.py's own emitters stay in its source.
        for body in codegen_hst_stubs.HST_CUSTOM_STUBS.values():
            self.assertNotIn("sr_native_mem", body)
            self.assertNotIn("SR_HOST(", body)
        text = (ROOT / "tools" / "codegen.py").read_text(encoding="utf-8")
        self.assertNotIn("sr_native_mem", text)
        # The title-specific MEMSET_FASTPATH emission site is retired (#363); the bulk stores
        # codegen.py still emits (the sv.q quad store) keep the whole-span check before any write.
        self.assertIn("(_a&15u)==0 && sr_guest_span_writable(_a,16u)", text)
        self.assertNotIn("memmove(SR_HOST(dest), SR_HOST(src), size)", text)
        self.assertNotIn("memset(SR_HOST(dest), val, size)", text)
        # The bulk helpers in recomp.h (#1170) keep their contract for the code that still
        # calls them (the native selftests): whole-span checks, the VRAM read-back before the
        # source pointer, and the write notification.
        header = (ROOT / "src" / "rt" / "recomp.h").read_text(encoding="utf-8")
        # #1049: the bodies copy through sr_guest_memmove/sr_guest_fill, which
        # split swizzled VRAM mirror spans into measured-contiguous pieces.
        memmove = _body(header, "sr_native_memmove")
        self.assertIn("sr_inrange_n(dest, size) && sr_inrange_n(src, size)", memmove)
        self.assertIn("sr_oor(dest, 0u, 1); sr_oor(src, 0u, 0);", memmove)
        self.assertLess(memmove.find("sr_heap_note_bulk_write(dest, size, pc)"),
                        memmove.find("sr_guest_memmove(dest, src, size)"))
        memset = _body(header, "sr_native_memset")
        self.assertIn("sr_inrange_n(dest, size)", memset)
        self.assertLess(memset.find("sr_heap_note_bulk_write(dest, size, pc)"),
                        memset.find("sr_guest_fill(dest, val, size)"))
        guest_memmove = _body(header, "sr_guest_memmove")
        self.assertIn("sr_ge_vram_read_prepare(sr_vram_cpu_address(src), size)", guest_memmove)
        self.assertLess(guest_memmove.find("sr_guest_vram_write_prepare_bytes(dst, size)"),
                        guest_memmove.find("memmove(SR_HOST(dst), SR_HOST(src), size)"))
        self.assertGreater(guest_memmove.find("sr_guest_vram_write_commit_bytes(dst, size)"),
                           guest_memmove.find("memmove(SR_HOST(dst), SR_HOST(src), size)"))
        for name, store in (("sr_guest_copy_out", "memcpy(SR_HOST(dst), in, run)"),
                            ("sr_guest_fill", "memset(SR_HOST(dst), value, run)")):
            body = _body(header, name)
            self.assertLess(body.find("sr_guest_vram_write_prepare_bytes(dst, run)"), body.find(store))
            self.assertGreater(body.find("sr_guest_vram_write_commit_bytes(dst, run)"), body.find(store))
        copy_in = _body(header, "sr_guest_copy_in")
        self.assertLess(copy_in.find("sr_guest_vram_read_prepare_bytes(src, run)"),
                        copy_in.find("memcpy(out, SR_HOST(src), run)"))

    def test_generic_memcpy_memset_preflight_before_sr_host(self) -> None:
        text = hle_sources.text()
        # The handlers through dmac_transfer, inside the one file that defines them (#307).
        dmac_file = dict(hle_sources.sources())[hle_sources.defining_file("dmac_transfer")]
        transfer = hle_sources.function_text("uint32_t dmac_transfer(CpuState *s, int try_only) {")
        dmac_start = dmac_file.index("static uint32_t h_DmacMemcpy")
        dmac = dmac_file[dmac_start:dmac_file.index(transfer, dmac_start) + len(transfer)]
        self.assertIn("sr_guest_span_prefix(src, n)", dmac)
        self.assertIn("sr_guest_span_prefix(dst, n)", dmac)
        # A span that runs past the guest arena is refused whole before any copy (#303): there is
        # no partial prefix copy, so the copy length is the request's.
        self.assertIn("if (src_prefix != n || dst_prefix != n) {", dmac)
        self.assertIn("const uint32_t effective = n;", dmac)
        self.assertNotIn("src_prefix < dst_prefix ? src_prefix : dst_prefix", dmac)
        self.assertNotIn("SCE_DMAC_EFFECTIVE_MAX", dmac)
        # Every copy goes through dmac_copy, after the span preflight above.
        self.assertIn("memmove(SR_HOST(dst), SR_HOST(src), n)", dmac)
        self.assertIn("dmac_copy(dst, src, effective)", dmac)
        self.assertLess(dmac.find("sr_guest_span_writable(dst, effective)"),
                        dmac.find("dmac_copy(dst, src, effective)"))
        memcpy_start = text.find("static uint32_t h_Memcpy")
        memcpy_end = text.find("static uint32_t", memcpy_start + 1)
        memcpy = text[memcpy_start:memcpy_end]
        self.assertIn("sr_guest_memmove(dst, src, n)", memcpy)
        self.assertNotIn("SR_HOST", memcpy)
        memset = text[text.find("static uint32_t h_Memset"):text.find("static uint32_t h_Memcpy")]
        self.assertIn("sr_guest_fill(dst, (uint8_t)val, n)", memset)
        self.assertNotIn("SR_HOST", memset)
        # The shared bulk helper calls the kernel-utility subsystem's registration run (#307).
        helper = hle_sources.function_text("static void hle_register_bulk_memory_handlers(void) {")
        self.assertIn("hle_register_bulk_memory_kernel_utils();", helper)
        registration = hle_sources.function_text("void hle_register_bulk_memory_kernel_utils(void) {")
        self.assertIn("sceKernelMemcpy", registration)
        self.assertIn("sceKernelMemset", registration)

    def test_funcdiff_register_parser_has_per_file_register_limits(self) -> None:
        text = (ROOT / "src" / "rt" / "funcdiff.c").read_text(encoding="utf-8")
        self.assertIn("parse_indexed_register(name, 'r', 31", text)
        self.assertIn("parse_indexed_register(name, 'f', 31", text)
        self.assertIn("parse_indexed_register(name, 'v', 127", text)
        self.assertNotIn("s->r[atoi(name + 1)]", text)
        self.assertNotIn("s->fi[atoi(name + 1)]", text)
        self.assertNotIn("s->vi[atoi(name + 1)]", text)

    def test_loader_uses_shared_span_for_the_full_segment(self) -> None:
        text = (ROOT / "src" / "rt" / "recomp.c").read_text(encoding="utf-8")
        load = text[text.find("void sr_load_segment"):text.find("/* Newlib malloc", text.find("void sr_load_segment"))]
        self.assertIn("sr_guest_span_writable(vaddr, len)", load)
        self.assertNotIn("SR_PHYS(end_vaddr) >", load)

    def test_ge_block_transfer_preflights_both_rectangles_before_side_effects(self) -> None:
        text = (ROOT / "src" / "rt" / "ge.c").read_text(encoding="utf-8")
        body = _body(text, "ge_block_transfer")
        readable = body.find("ge_transfer_rect(srcBase")
        writable = body.find("ge_transfer_rect(dstBase")
        gpu_hook = body.find("s_gpu->xfer")
        flush = body.find("s_gpu->flush")
        copy = body.find("memmove")
        dirty = body.find("sr_guest_vram_write_commit_bytes")
        self.assertTrue(0 <= readable < gpu_hook < copy)
        self.assertTrue(0 <= writable < flush < copy < dirty)
        self.assertNotIn("if (!sr_inrange(so0)", body)
        # Both rectangles: checked arithmetic, then the whole span inside the arena (#3474).
        rect = _body(text, "ge_transfer_rect")
        self.assertTrue(0 <= rect.find("sr_guest_rect_geometry")
                        < rect.find("sr_guest_span_writable_any_view(out->first, out->total_bytes)"))
        # A row through a swizzled VRAM mirror is copied piecewise, before the plain row's host
        # pointers, and never by the GPU-side blit.
        any_view = body.find("ge_transfer_row_any_view(dofs, so, src.row_bytes)")
        plain = body.find("sr_guest_span_readable_current(so, src.row_bytes)")
        self.assertTrue(0 <= gpu_hook < any_view < plain < copy)
        self.assertIn("if (!any_view && s_gpu && s_gpu->xfer", body)
        # The blit is kept from any transfer that touches a swizzled view, even inside one block.
        self.assertIn("ge_span_touches_swizzled_view(src.first, src.total_bytes)", body)
        self.assertIn("ge_span_touches_swizzled_view(dst.first, dst.total_bytes)", body)
        touches = _body(text, "ge_span_touches_swizzled_view")
        self.assertIn("end > 0x04200000ull", touches)
        self.assertIn("end > 0x04600000ull", touches)
        row = _body(text, "ge_transfer_row_any_view")
        self.assertIn("sr_guest_copy_in(row, so, bytes)", row)
        self.assertIn("sr_guest_copy_out(dofs, row, bytes)", row)
        self.assertNotRegex(row, _GUEST_HOST_POINTER)

    def test_vram_dump_preflights_the_span_before_its_host_pointer(self) -> None:
        body = _body((ROOT / "src" / "rt" / "ge.c").read_text(encoding="utf-8"), "ge_vramdump_write")
        readable = body.find("sr_guest_span_readable_current(GE_CAPTURE_VRAM_BASE, GE_CAPTURE_VRAM_SIZE)")
        opened = body.find("fopen(")
        host = body.find("SR_HOST(GE_CAPTURE_VRAM_BASE)")
        self.assertTrue(0 <= readable < opened < host)

    def test_ge_direct_guest_host_pointers_have_named_complete_span_owners(self) -> None:
        # PSP-VRAM-MIRROR-001 preserves the low five bits. The caller proves that
        # the whole word fits before the GE maps its first byte.
        header = (ROOT / "src" / "rt" / "recomp.h").read_text(encoding="utf-8")
        store = " ".join(_body(header, "sr_w32_pc").split())
        self.assertIn("sr_vram_cpu_aperture(a) && !(a & 3u) && sr_store_plain() && "
                      "sr_ge_vram_store_word && sr_ge_vram_store_word(a, v)", store)
        cases: dict[Path, dict[str, tuple[str, ...]]] = {
            ROOT / "src" / "rt" / "ge.c": {
                "ge_decode_tex_rgba": ("sr_guest_rect_readable",),
                # The plain rows' host pointers are formed only for rows that run through no
                # swizzled VRAM mirror, inside the rectangles ge_transfer_rect proved whole.
                "ge_block_transfer": ("ge_transfer_rect(srcBase", "ge_transfer_rect(dstBase",
                                      "sr_guest_span_hits_swizzled_vram_mirror(dofs, dst.row_bytes)",
                                      "sr_guest_span_readable_current(so, src.row_bytes)"),
                "ge_vramdump_write": ("sr_guest_span_readable",),
                "ge_tr_hash_span": ("sr_guest_span_readable",),
                # A movie picture's row, inside the span movie_span proved whole when the picture
                # was noted or the texture was compared (test_movie_rows_are_read_only_inside_a_
                # proved_span); through a reordering VRAM view, one run a host pointer covers at a time.
                "movie_row": ("movie_reordered(at)", "sr_guest_host_run(at + i, bytes - i)"),
                "movie_mutant_fold": ("sr_guest_span_readable",),
                "sr_enhancement_widen_clip_x": ("sr_guest_span_writable_at",),
                "cull_sweep": ("sr_guest_span_readable",),
                "ge_read_span": ("ge_vram_view_span", "sr_guest_vram_read_prepare_bytes"),
                "ge_vram_view_span": ("sr_vram_cpu_aperture", "0x00200000u"),
                # A VRAM vertex span is read as it is only after one check of the whole span
                # finds nothing any load inside it would collect.
                "ge_vram_quiet_bytes": ("ge_vram_view_span", "ge_zbuf_range_overlaps",
                                        "vram_read_quiet"),
                "ge_vram_quiet_span": ("ge_vram_quiet_bytes(addr, bytes)",),
                # A display-list window in VRAM is opened only by one ge_vram_quiet_bytes check
                # of its whole span (#3288); ge_list_word reads only inside that window, and
                # its SR_HOST appears only in the mutant build (SR_GE_LIST_WINDOW_MUTANT == 2).
                "ge_list_word_open": ("sr_vram_cpu_aperture(addr)",
                                      "ge_vram_quiet_bytes(addr, n)"),
                "ge_list_word": ("addr >= w->lo && addr <= w->hi - 4u",),
                "ge_zbuf_copy_row": ("sr_inrange_n(addr, run * 2u)",),
                "sr_ge_vram_store_word": ("sr_vram_cpu_address(addr)", "ge_zbuf_range_overlaps(canonical, 4u)",
                                          "memcpy(SR_HOST_LINEAR(canonical), &value, sizeof value)"),
                "ge_ram_span": ("phys < SR_RAM_BASE", "phys >= SR_GUEST_RAM_END", "bytes > SR_GUEST_RAM_END - phys"),
                # The vertex readers load host bytes only from the span vtx_linear_begin
                # proved whole through ge_ram_span or ge_vram_quiet_span.
                "vtx_linear_begin": ("ge_ram_span(addr, (uint32_t)v->stride)",
                                     "ge_vram_quiet_span(addr, (uint32_t)v->stride)"),
                "ge_fb_direct_span": ("phys >= SR_VRAM_CPU_BASE", "phys <= vram_end",
                                      "width <= vram_end - phys"),
                "ge_fb_host": ("ge_fb_direct_span(phys, width)",),
                # The RGB-only clear writes rows in place only after one ge_fb_direct_span
                # check of the whole span from its first pixel to its last.
                "fill_rect_clear_rgb8888": ("ge_fb_direct_span(first, end - first)",),
            },
            ROOT / "src" / "rt" / "ge_capture.c": {
                "ge_capture_begin": ("sr_guest_span_readable",),
                "append_page": ("sr_guest_span_readable",),
                "note_span": ("sr_guest_span_readable",),
                "ge_capture_apply": ("sr_guest_span_writable",),
            },
            ROOT / "src" / "rt" / "gpu_sdl3vk" / "ge_gpu.c": {
                "write_guest_fb": ("gegpu_validate_guest_fb_descriptor",),
                "target_upload": ("gegpu_validate_guest_fb_descriptor",),
                "target_patch_vram_dirty": ("gegpu_validate_guest_fb_descriptor",),
                "tex_source_ptr": ("sr_guest_span_readable",),
                "depth_readback_rows": ("sr_inrange_n(addr, 2u)",),
            },
        }
        for path, owners in cases.items():
            text = path.read_text(encoding="utf-8")
            if path.name == "ge.c":
                # The standalone VRAM decoder CLI build reads a private captured 2 MiB
                # image through ge_vram_cli_read8, which bounds-checks every byte; it
                # never touches guest memory. Blank those branches (their production #else
                # branches stay in the census), but require the check.
                self.assertIn("ge_vram_cli_bad_read = 1;", text)
                text = _blank_vram_decoder_cli(text)
            if path.name == "ge_gpu.c":
                # Ignore the explicitly synthetic Vulkan selftest block. Production
                # code before and after it remains in the census.
                start = text.find("#ifdef SR_GPU_COHERENCE_SELFTEST")
                end = text.find("#endif", start)
                self.assertGreaterEqual(start, 0)
                self.assertGreater(end, start)
                text = text[:start] + (" " * (end + len("#endif") - start)) + text[end + len("#endif"):]

            ranges = {}
            for owner, required in owners.items():
                ranges[owner] = _range(text, owner)
                body = _body(text, owner)
                for token in required:
                    self.assertIn(token, body, f"{path.name}:{owner} lost {token}")

            for match in _GUEST_HOST_POINTER.finditer(text):
                containing = [name for name, (lo, hi) in ranges.items() if lo <= match.start() < hi]
                self.assertEqual(
                    len(containing), 1,
                    f"{path.name}:{text.count(chr(10), 0, match.start()) + 1} has an unowned direct guest host pointer",
                )

    def test_movie_rows_are_read_only_inside_a_proved_span(self) -> None:
        """movie_row checks nothing itself: movie_span proves the whole picture, and every reader of rows
        is handed a span it proved (a note's own, or the one just checked)."""
        text = (ROOT / "src" / "rt" / "ge.c").read_text(encoding="utf-8")
        span = _body(text, "movie_span")
        in_arena = span.find("sr_inrange_n(addr, (uint32_t)total)")
        one_view = span.find("if ((at ^ last) & ~0x001FFFFFu) return 0;")
        plain = span.find("!sr_guest_span_readable(at, (uint32_t)total)")
        self.assertTrue(0 <= in_arena < one_view < plain < span.find("*canon = at;"))
        readers = [name for name in ("movie_hash_rows", "movie_one_colour", "sr_movie_find_copy")
                   if "movie_row(" in _body(text, name)]
        self.assertEqual(readers, ["movie_hash_rows", "movie_one_colour", "sr_movie_find_copy"])
        ranges = [_range(text, name) for name in (*readers, "movie_row")]
        for match in re.finditer(r"\bmovie_row\(", text):
            self.assertTrue(any(lo <= match.start() < hi for lo, hi in ranges) or
                            text.startswith("static const uint8_t *", text.rfind("\n", 0, match.start()) + 1),
                            f"ge.c:{text.count(chr(10), 0, match.start()) + 1} reads a movie row outside its readers")
        note = _body(text, "sr_movie_note_strip")
        proved = note.find("if (!movie_span(addr, stride, fmt, width, height, &canon, &bytes)) return;")
        self.assertTrue(0 <= proved < note.find("movie_hash_rows(canon") and proved < note.find("movie_one_colour(canon"))
        self.assertIn("movie_span(n->addr, stride, fmt, width, n->height + height, &grown_at, &grown)", note)
        copy = _body(text, "sr_movie_find_copy")
        self.assertTrue(0 <= copy.find("if (!movie_span(addr, stride, fmt, n->width, n->height, &canon, &bytes)")
                        < copy.find("movie_row(canon"))

    def test_host_pointer_census_counts_every_raw_form(self) -> None:
        text = chr(10).join([
            "a = SR_HOST(x);",
            "b = SR_HOST_LINEAR(x);",
            "c = SR_HOST_LINEAR (x);",
            "d = g_mem + off;",
            "e = &g_mem[off];",
            "if (!g_mem) return;",
            "f = SR_HOSTNAME(x);",
        ])
        found = [text.count(chr(10), 0, m.start()) + 1 for m in _GUEST_HOST_POINTER.finditer(text)]
        self.assertEqual(found, [1, 2, 3, 4, 5])

    def test_decoder_cli_blanking_keeps_the_production_else_branch(self) -> None:
        text = chr(10).join([
            "static const uint8_t *span(uint32_t addr) {",
            "#ifdef SR_GE_VRAM_DECODER_CLI",
            "    return cli_host(addr);",
            "#if defined(CLI_NESTED)",
            "    nested_cli();",
            "#else",
            "    nested_cli_else();",
            "#endif",
            "#else",
            "#ifdef PRODUCTION_NESTED",
            "    production_nested();",
            "#endif",
            "    return SR_HOST(addr);",
            "#endif",
            "}",
            "#ifdef SR_GE_VRAM_DECODER_CLI",
            "int cli_only;",
            "#endif",
            "int after;",
        ])
        blanked = _blank_vram_decoder_cli(text).split(chr(10))
        self.assertEqual(len(blanked), len(text.split(chr(10))), "line numbers are kept")
        kept = [line.strip() for line in blanked if line.strip()]
        self.assertEqual(kept, [
            "static const uint8_t *span(uint32_t addr) {",
            "#ifdef PRODUCTION_NESTED",
            "production_nested();",
            "#endif",
            "return SR_HOST(addr);",
            "}",
            "int after;",
        ])

    def test_texture_hash_uses_the_checked_source_capability(self) -> None:
        text = (ROOT / "src" / "rt" / "gpu_sdl3vk" / "ge_gpu.c").read_text(encoding="utf-8")
        body = _body(text, "tex_hash")
        self.assertIn("tex_source_ptr", body)
        self.assertNotIn("SR_HOST", body)

    def test_framebuffer_target_is_validated_before_slot_or_image_allocation(self) -> None:
        text = (ROOT / "src" / "rt" / "gpu_sdl3vk" / "ge_gpu.c").read_text(encoding="utf-8")
        body = _body(text, "target_color_acquire")
        check = body.find("gegpu_validate_guest_fb_descriptor")
        slot = body.find("target_slot_acquire")
        image = body.find("make_image")
        self.assertTrue(0 <= check < slot < image)


if __name__ == "__main__":
    unittest.main()

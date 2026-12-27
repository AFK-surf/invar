#!/usr/bin/env python3
"""Tests of `invar audit`'s INVAR_E002_RENDERER_LOCKSTEP: all 5 GPU renderers of AGENTS.md 1.5 checked, WebGPU's
markers its own (INST taken from host.js's bridge, WGPU_RECT_WGSL), and a renderer missing or out of lockstep caught.

Run: python3 scripts/test_renderer_lockstep_audit.py
"""
import importlib.machinery
import importlib.util
import os
import re
import shutil
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
# How the tests start it: test-invar-cli.sh hands them a wrapper that runs it from bytecode it keeps.
INVAR_RUN = os.environ.get("INVAR_RUN") or os.path.join(HERE, "invar")


def _load_cli():
    loader = importlib.machinery.SourceFileLoader("invar_cli_renderer_lockstep", INVAR_RUN)
    spec = importlib.util.spec_from_loader(loader.name, loader)
    mod = importlib.util.module_from_spec(spec)
    loader.exec_module(mod)
    return mod


CLI = _load_cli()
WGPU = "web/host_webgpu.js"
RENDERERS = [
    "packages/host/native/apple_metal_core.h",
    "packages/host/native/gles_render.h",
    "packages/host/native/win_render.cpp",
    WGPU,
    "web/host.js",
]


class RendererLockstep(unittest.TestCase):
    def tree(self, edit=None, drop=None):
        td = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, td, True)
        for rel in RENDERERS:
            if rel == drop:
                continue
            for part in (rel,) + CLI.RENDERER_PARTS.get(rel, ()):
                with open(os.path.join(ROOT, part), encoding="utf-8") as f:
                    src = f.read()
                if edit and part in edit:
                    src = edit[part](src)
                fp = os.path.join(td, part)
                os.makedirs(os.path.dirname(fp), exist_ok=True)
                with open(fp, "w", encoding="utf-8") as f:
                    f.write(src)
        return dict(CLI.renderer_lockstep_audit(td))

    def test_repository_checks_all_five_in_lockstep(self):
        self.assertEqual(CLI.renderer_lockstep_audit(ROOT), [(rel, []) for rel in RENDERERS])

    def test_missing_webgpu_renderer_is_caught(self):
        self.assertIsNone(self.tree(drop=WGPU)[WGPU])

    def test_webgpu_without_its_fast_rect_is_caught(self):
        got = self.tree(edit={WGPU: lambda s: s.replace("WGPU_RECT_WGSL", "WGPU_RECT")})
        self.assertEqual(got[WGPU], ["frect/FS_RECT/WGPU_RECT_WGSL"])

    def test_webgpu_stride_of_its_own_is_caught(self):
        got = self.tree(edit={WGPU: lambda s: s.replace("function createWebGPUModule(B) {", "function createWebGPUModule(B) {\n    const INST = 64;", 1)})
        self.assertEqual(got[WGPU], ["stride=64"])

    def test_webgpu_not_taking_inst_from_the_bridge_is_caught(self):
        got = self.tree(edit={WGPU: lambda s: s.replace("      INST,\n", "", 1)})
        self.assertEqual(got[WGPU], ["stride=64"])

    def test_webgpu_inst_only_as_itself_from_the_bridge(self):
        for repl in ("      BLUR_LAYERS: INST,\n", "      INST : foo,\n", "      /* INST */\n", "      // INST,\n"):
            with self.subTest(repl=repl.strip()):
                got = self.tree(edit={WGPU: lambda s, r=repl: s.replace("      INST,\n", r, 1)})
                self.assertEqual(got[WGPU], ["stride=64"])

    def test_webgpu_inst_from_a_second_bridge_destructure(self):
        def move(s):
            m = re.search(r"\bconst\s*\{[^}]*\}\s*=\s*B\s*;", s)
            self.assertIsNotNone(m)
            head = s[:m.end()].replace("      INST,\n", "", 1)
            return head + "\n    const { INST } = B;" + s[m.end():]
        self.assertEqual(self.tree(edit={WGPU: move})[WGPU], [])

    def test_d3d11_shaders_read_from_its_core(self):
        core = "packages/host/native/win_d3d_core.h"
        got = self.tree(edit={core: lambda s: s.replace("frect", "frest")})
        self.assertEqual(got["packages/host/native/win_render.cpp"], ["frect/FS_RECT/WGPU_RECT_WGSL"])

    def test_d3d11_passes_read_with_it(self):
        passes = "packages/host/native/win_d3d_passes.h"
        got = self.tree(edit={passes: lambda s: s.replace("MB_BLUR_LAYERS", "MB_BLUR_TIERS")})
        self.assertEqual(got["packages/host/native/win_render.cpp"], ["MB_BLUR_LAYERS/blPy"])

    def test_webgl2_stride_still_checked(self):
        got = self.tree(edit={"web/host.js": lambda s: s.replace("const INST = 64;", "const INST = 48;")})
        self.assertEqual(got["web/host.js"], ["stride=64"])
        self.assertEqual(got[WGPU], [])


if __name__ == "__main__":
    unittest.main()

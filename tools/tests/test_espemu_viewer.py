# Copyright (C) 2026 Midworld Kim
# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import unittest


class ViewerTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("node"), "Node.js required")
    def test_frame_and_call_samples(self):
        viewer = Path(__file__).resolve().parents[1] / "espemu-viewer.html"
        script = r'''
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const html = fs.readFileSync(process.argv[1], 'utf8');
const script = html.match(/<script>([\s\S]*?)<\/script>/)[1];
const canvas = new Proxy({}, {get: () => () => {}});
function element() {
  return {children: [], style: {}, width: 920, height: 210,
    appendChild(child) { this.children.push(child); },
    replaceChildren() { this.children = []; },
    getContext() { return canvas; }};
}
const elements = new Map();
const document = {
  getElementById(id) {
    if (!elements.has(id)) elements.set(id, element());
    return elements.get(id);
  },
  createElement: element, addEventListener() {}
};
const profile = {sequence: 1, interval_us: 2000000, wall_interval_s: 4, frames: 2,
  fps_millihz: 60000, sram_free: 0, sram_min: 0, sram_block: 0, stack_free: 0,
  psram_free: 0, psram_min: 0, psram_total: 0};
for (const phase of ['run', 'core', 'cpu', 'gte', 'gpu', 'spu', 'mdec', 'cd',
  'vout', 'hw', 'rcnt', 'wait', 'gpu_wait', 'copy', 'scale', 'scale_wait', 'scale_submit', 'video_rpc',
  'input_rpc', 'disc_rpc', 'report'])
  profile[phase] = {count: 2, total_us: 0, max_us: 0};
profile.gpu = {count: 2, total_us: 2000, max_us: 1500};
profile.gpu_wait = {count: 4, total_us: 1000, max_us: 400};
profile.disc_rpc = {count: 3, total_us: 3000, max_us: 2000};
const context = {document, window: {addEventListener() {}},
  setTimeout() {}, setInterval() {}, fetch: () => new Promise(() => {}),
  input: {profile, profile_age_s: 0, history: [profile]}};
vm.runInNewContext(script + '\nshowProfile(input);', context);
const rows = elements.get('phases').children.map(
  row => row.children.map(cell => String(cell.textContent)));
const row = name => rows.find(cells => cells[0] === name);
assert.deepEqual(row('GPU'), ['GPU', 'Frame', '2', '1.00 ms', '1.50 ms', '1.00 ms']);
assert.deepEqual(row('GPU wait'), ['GPU wait', 'Call', '4', '0.25 ms', '0.40 ms', '0.50 ms']);
assert.deepEqual(row('GTE'), ['GTE', 'Frame', '2', '0.00 ms', '0.00 ms', '0.00 ms']);
assert.deepEqual(row('Disc RPC'), ['Disc RPC', 'Call', '3', '1.00 ms', '2.00 ms', '1.50 ms']);
assert.equal(row('Core remainder')[1], 'Frame');
assert.equal(row('Video conversion')[1], 'Frame');
assert.ok(html.includes('<th>Sample unit</th>'));
assert.ok(html.includes('<th>Max / sample</th>'));
'''
        result = subprocess.run([shutil.which("node"), "-e", script, str(viewer)],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()

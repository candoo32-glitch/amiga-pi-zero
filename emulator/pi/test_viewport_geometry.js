const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');

const html = fs.readFileSync(__dirname + '/index.html', 'utf8');
const match = html.match(/function parseActiveRasterMetadata\(view,flags\)\{[^\n]*\}/);
assert.ok(match, 'production per-frame raster metadata parser exists');
const parse = vm.runInNewContext('(' + match[0] + ')');

const oldPacket = new DataView(new ArrayBuffer(20));
assert.equal(parse(oldPacket, 0), null, 'old stream packets retain full-frame fallback');
const packet = new DataView(new ArrayBuffer(28));
packet.setUint8(20, 1);
packet.setUint16(22, 56, false);
packet.setUint16(24, 400, false);
assert.deepEqual(JSON.parse(JSON.stringify(parse(packet, 8))), {top: 56, height: 400});
packet.setUint8(20, 2);
assert.throws(() => parse(packet, 8), /unsupported raster metadata version/);
packet.setUint8(20, 1);
packet.setUint16(22, 500, false);
packet.setUint16(24, 20, false);
assert.throws(() => parse(packet, 8), /invalid raster bounds/);
assert.doesNotMatch(html, /monitorVideoGeometry/, 'active bounds are not delayed by debug polling');
assert.match(html, /setActiveViewport\(raster\.top,raster\.height\)/, 'each video packet applies its captured display bounds');
console.log('Per-frame raster bounds parsing and validation checks passed');

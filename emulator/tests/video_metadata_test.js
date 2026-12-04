'use strict';

const assert = require('assert');
const fs = require('fs');
const vm = require('vm');

const htmlPath = process.argv[2] || 'pi/index.html';
const html = fs.readFileSync(htmlPath, 'utf8');
const script = html.match(/<script>([\s\S]*?)<\/script>/);
assert(script, 'browser script exists');
new vm.Script(script[1]);
const helperLine = html.split('\n').find(line =>
	line.startsWith('function parseActiveRasterMetadata('));
assert(helperLine, 'browser raster metadata parser exists');
const parseMetadata = vm.runInNewContext(
	'(()=>{' + helperLine + ';return parseActiveRasterMetadata;})()');

const oldPacket = new DataView(new ArrayBuffer(20));
assert.strictEqual(parseMetadata(oldPacket, 0), null,
	'legacy 20-byte video headers remain accepted');

const packet = new DataView(new ArrayBuffer(28));
packet.setUint8(20, 1);
packet.setUint16(22, 56, false);
packet.setUint16(24, 400, false);
const bounds = parseMetadata(packet, 8);
assert.strictEqual(bounds.top, 56, 'active top is decoded big endian');
assert.strictEqual(bounds.height, 400, 'active height is decoded big endian');

packet.setUint8(20, 2);
assert.throws(() => parseMetadata(packet, 8), /unsupported raster metadata version/);
packet.setUint8(20, 1);
packet.setUint16(22, 500, false);
packet.setUint16(24, 20, false);
assert.throws(() => parseMetadata(packet, 8), /invalid raster bounds/);

assert(!html.includes('monitorVideoGeometry'),
	'normal stream no longer polls debug geometry');
assert(html.includes('setActiveViewport(raster.top,raster.height)'),
	'video decode applies bounds from each packet');
assert(html.includes("fetch('/frame.rle'") && html.includes('source!==b.length'),
	'legacy /frame.rle parser remains available');
console.log('Versioned raster metadata and legacy video-header parsing verified');

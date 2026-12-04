const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');

const html = fs.readFileSync(__dirname + '/index.html', 'utf8');
assert.doesNotMatch(html, /id="audio"|Enable sound/, 'separate sound button is removed');
assert.match(html, /video\.stream\?audio=1/, 'audio is requested in the initial AV stream');
assert.match(html, /window\.addEventListener\('pointerdown',[^\n]*unlockAudioPlayback/);
assert.match(html, /window\.addEventListener\('keydown',[^\n]*unlockAudioPlayback/);
assert.match(html, /window\.addEventListener\('touchend',[^\n]*unlockAudioPlayback/);

const match = html.match(/async function unlockAudioPlayback\(\)\{[\s\S]*?\n\}/);
assert.ok(match, 'audio unlock handler exists');
class TestAudioContext {
  constructor(options) { this.options = options; this.state = 'suspended'; this.resumes = 0; }
  addEventListener() {}
  async resume() { this.resumes++; this.state = 'running'; }
}
const sandbox = {
  window: { AudioContext: TestAudioContext },
  audioContext: null,
  audioBaseSample: 100,
  audioBaseTime: 9,
  audioStatus: { textContent: '' },
};
async function main() {
  const result = await vm.runInNewContext(
    `${match[0]}\nunlockAudioPlayback().then(()=>({state:audioContext.state,resumes:audioContext.resumes,sample:audioBaseSample,time:audioBaseTime,status:audioStatus.textContent,rate:audioContext.options.sampleRate}));`,
    sandbox
  );
  assert.deepEqual(JSON.parse(JSON.stringify(result)), {
    state: 'running', resumes: 1, sample: null, time: 0,
    status: 'Audio on · synchronized with video', rate: 44100,
  });
  console.log('AV stream requests audio by default; gesture unlock resumes and re-anchors audio');
}
main().catch(error => { console.error(error); process.exitCode = 1; });

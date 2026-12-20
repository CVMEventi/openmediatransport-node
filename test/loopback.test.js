// Sender and receiver in one process, over the local network stack.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { Sender, Receiver, FrameType, Codec, VideoFlags, PreferredVideoFormat, Quality } from '../index.js';

const skip = process.env.OMT_SKIP_LOOPBACK ? 'OMT_SKIP_LOOPBACK is set' : false;
let counter = 0;
const uniqueName = (what) => `omt-node ${what} ${process.pid}-${++counter}`;

const W = 128, H = 72;

function bgra(value) {
  const data = Buffer.alloc(W * H * 4);
  for (let i = 0; i < data.length; i += 4) {
    data[i] = value; data[i + 1] = value; data[i + 2] = value; data[i + 3] = 255;
  }
  return data;
}

const videoFrame = (data, extra = {}) => ({
  type: FrameType.Video,
  codec: Codec.BGRA,
  flags: VideoFlags.None,
  width: W,
  height: H,
  stride: W * 4,
  frameRateN: 60,
  frameRateD: 1,
  data,
  ...extra,
});

// Keep sending until the receiver gets a frame of the wanted type.
async function exchange(tx, rx, frame, type, { timeout = 20_000 } = {}) {
  const deadline = Date.now() + timeout;
  while (Date.now() < deadline) {
    await tx.send(frame);
    const got = await rx.receive(100, type);
    if (got) return got;
  }
  throw new Error(`no frame of type ${type} within ${timeout} ms`);
}

async function pair(t, format = PreferredVideoFormat.BGRA) {
  const tx = new Sender(uniqueName('loopback'), Quality.High);
  const rx = new Receiver(tx.address, FrameType.Video | FrameType.Audio | FrameType.Metadata, format);
  t.after(() => { rx.destroy(); tx.destroy(); });
  return { tx, rx };
}

test('video goes through the codec and back', { skip }, async (t) => {
  const { tx, rx } = await pair(t);
  const frame = await exchange(tx, rx, videoFrame(bgra(180), { frameMetadata: '<frame n="1"/>' }), FrameType.Video);

  assert.equal(frame.type, FrameType.Video);
  assert.equal(frame.width, W);
  assert.equal(frame.height, H);
  assert.equal(frame.codec, Codec.BGRA);
  assert.ok(frame.data.length >= W * H * 4);
  assert.equal(frame.frameMetadata, '<frame n="1"/>');
  assert.equal(frame.metadata, undefined);
  // VMX is lossy: a flat grey should come back close to its value.
  const centre = (H / 2 * W + W / 2) * 4;
  assert.ok(Math.abs(frame.data[centre] - 180) <= 8, `got ${frame.data[centre]}`);

  const stats = tx.getVideoStatistics();
  assert.equal(typeof stats.frames, 'bigint');
  assert.ok(stats.frames > 0n);
});

test('audio goes through', { skip }, async (t) => {
  const { tx, rx } = await pair(t);
  const channels = 2, samplesPerChannel = 480;
  const data = new Float32Array(channels * samplesPerChannel);
  data.fill(0.25, 0, samplesPerChannel);
  data.fill(-0.5, samplesPerChannel);
  const frame = await exchange(tx, rx, {
    type: FrameType.Audio, codec: Codec.FPA1, sampleRate: 48000, channels, samplesPerChannel, data,
  }, FrameType.Audio);

  assert.equal(frame.channels, channels);
  assert.equal(frame.sampleRate, 48000);
  assert.ok(frame.samplesPerChannel > 0);
  const samples = new Float32Array(frame.data.buffer, frame.data.byteOffset, frame.data.length / 4);
  assert.ok(Math.abs(samples[0] - 0.25) < 0.01, `left ${samples[0]}`);
  assert.ok(Math.abs(samples[frame.samplesPerChannel] + 0.5) < 0.01, `right ${samples[frame.samplesPerChannel]}`);
});

test('metadata goes both ways', { skip }, async (t) => {
  const { tx, rx } = await pair(t);
  await exchange(tx, rx, videoFrame(bgra(0)), FrameType.Video);

  const deadline = Date.now() + 10_000;
  let fromSender = null;
  while (!fromSender && Date.now() < deadline) {
    await tx.sendMetadata('<hello from="sender"/>');
    const m = await rx.receive(200, FrameType.Metadata);
    if (m?.metadata === '<hello from="sender"/>') fromSender = m;
  }
  assert.ok(fromSender, 'receiver got the metadata');
  assert.ok(fromSender.data.length > 0);

  let fromReceiver = null;
  while (!fromReceiver && Date.now() < deadline) {
    rx.sendMetadata('<hello from="receiver"/>');
    const m = await tx.receive(200);
    if (m?.metadata === '<hello from="receiver"/>') fromReceiver = m;
  }
  assert.ok(fromReceiver, 'sender got the metadata');
});

test('tally reaches the sender', { skip }, async (t) => {
  const { tx, rx } = await pair(t);
  await exchange(tx, rx, videoFrame(bgra(0)), FrameType.Video);
  rx.setTally({ program: true, preview: false });

  const deadline = Date.now() + 10_000;
  let tally;
  while (Date.now() < deadline) {
    ({ tally } = await tx.getTally(200));
    if (tally.program === 1) break;
  }
  assert.deepEqual(tally, { program: 1, preview: 0 });
});

test('sender information reaches the receiver', { skip }, async (t) => {
  // Set before the receiver connects: libomt can miss a receiver whose
  // connection is still being accepted when the information changes.
  const tx = new Sender(uniqueName('info'));
  tx.setSenderInformation({ productName: 'omt-node tests', manufacturer: 'CVM Eventi', version: '1.2.3' });
  const rx = new Receiver(tx.address, FrameType.Video | FrameType.Metadata, PreferredVideoFormat.BGRA);
  t.after(() => { rx.destroy(); tx.destroy(); });

  // The information travels as an <OMTInfo> metadata frame, which libomt
  // applies once the receiver reads metadata.
  const deadline = Date.now() + 10_000;
  let info;
  while (Date.now() < deadline) {
    await tx.send(videoFrame(bgra(0)));
    await rx.receive(100);
    info = rx.getSenderInformation();
    if (info.productName) break;
  }
  assert.deepEqual(info, { productName: 'omt-node tests', manufacturer: 'CVM Eventi', version: '1.2.3' });
});

test('frames sent without awaiting arrive in order', { skip }, async (t) => {
  const { tx, rx } = await pair(t);
  await exchange(tx, rx, videoFrame(bgra(0)), FrameType.Video);
  while (await rx.receive(50, FrameType.Video)); // drain

  const count = 30;
  const sends = [];
  for (let i = 0; i < count; i++) {
    sends.push(tx.send(videoFrame(bgra(i * 8), { frameMetadata: `<n>${i}</n>` })));
  }

  const seen = [];
  const sent = Promise.all(sends);
  while (seen.length < count) {
    const frame = await rx.receive(2000, FrameType.Video);
    if (!frame) break; // a dropped frame at the end
    const n = Number(/<n>(\d+)<\/n>/.exec(frame.frameMetadata ?? '')?.[1]);
    if (!Number.isNaN(n)) seen.push(n);
    if (n === count - 1) break;
  }
  await sent;

  assert.ok(seen.length >= count / 2, `received ${seen.length} of ${count}`);
  for (let i = 1; i < seen.length; i++) assert.ok(seen[i] > seen[i - 1], `order: ${seen.join(',')}`);
});

test('a paced video send does not hold up audio', { skip }, async (t) => {
  const tx = new Sender(uniqueName('pacing'));
  t.after(() => tx.destroy());
  // 2 fps: back-to-back video sends wait about 500 ms each for their slot.
  const slow = videoFrame(bgra(0), { frameRateN: 2 });
  const videos = [tx.send(slow), tx.send(slow), tx.send(slow)];

  const started = performance.now();
  await tx.send({
    type: FrameType.Audio, codec: Codec.FPA1, sampleRate: 48000, channels: 1, samplesPerChannel: 480,
    data: new Float32Array(480),
  });
  assert.ok(performance.now() - started < 400, `audio waited ${Math.round(performance.now() - started)} ms`);
  await Promise.all(videos);
});

test('destroy while calls are pending', { skip }, async () => {
  const tx = new Sender(uniqueName('destroy'));
  const rx = new Receiver(tx.address);

  const pendingReceive = rx.receive(500);
  const pendingTally = rx.getTally(500);
  const pendingMetadata = tx.receive(500);
  const pendingSends = [tx.send(videoFrame(bgra(1))), tx.send(videoFrame(bgra(2)))];

  rx.destroy();
  tx.destroy();

  // Frames already in flight may still arrive: what matters is that the
  // calls settle without touching freed native objects.
  const received = await pendingReceive;
  assert.ok(received === null || received.type === FrameType.Video);
  assert.equal(typeof (await pendingTally).changed, 'number');
  assert.equal(await pendingMetadata, null);
  for (const result of await Promise.all(pendingSends)) assert.equal(typeof result, 'number');
});

test('many senders and receivers can be created and dropped', { skip }, async () => {
  for (let i = 0; i < 10; i++) {
    const tx = new Sender(uniqueName('churn'));
    const rx = new Receiver(tx.address);
    const pending = rx.receive(50);
    rx.destroy();
    tx.destroy();
    await pending;
  }
});

test('instances dropped without destroy are released by the garbage collector', { skip }, async () => {
  const { spawnSync } = await import('node:child_process');
  const script = `
    import { Sender, Receiver, FrameType, Codec } from ${JSON.stringify(new URL('../index.js', import.meta.url).href)};
    const data = new Uint8Array(64 * 16);
    for (let i = 0; i < 20; i++) {
      const tx = new Sender('omt-node gc ' + process.pid + '-' + i);
      new Receiver(tx.address);
      await tx.send({ type: FrameType.Video, codec: Codec.BGRA, width: 16, height: 16, stride: 64, data });
    }
    for (let i = 0; i < 5; i++) { globalThis.gc(); await new Promise((r) => setTimeout(r, 50)); }
    console.log('ok');
  `;
  const child = spawnSync(process.execPath, ['--expose-gc', '--input-type=module', '-e', script], {
    encoding: 'utf8',
    timeout: 60_000,
  });
  assert.equal(child.status, 0, child.stderr);
  assert.equal(child.stdout.trim(), 'ok');
});

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { createRequire } from 'node:module';
import * as omt from '../index.js';

const { Sender, Receiver, FrameType, Codec, VideoFlags } = omt;

test('the addon loads', () => {
  assert.equal(omt.isSupported(), true);
});

test('enums match libomt.h', () => {
  const native = createRequire(import.meta.url)('../build/Release/omt.node');
  for (const [key, value] of Object.entries(native.constants)) {
    const [group, name] = key.split('.');
    assert.equal(omt[group][name], value, key);
  }
});

test('enums are frozen', () => {
  for (const name of ['FrameType', 'Codec', 'Quality', 'ColorSpace', 'VideoFlags', 'PreferredVideoFormat', 'ReceiveFlags']) {
    assert.ok(Object.isFrozen(omt[name]), name);
  }
});

const video = (overrides = {}) => ({
  type: FrameType.Video,
  codec: Codec.BGRA,
  width: 16,
  height: 16,
  stride: 64,
  frameRateN: 30,
  frameRateD: 1,
  data: new Uint8Array(64 * 16),
  ...overrides,
});

test('send validates frames before queuing them', async (t) => {
  const tx = new Sender(`omt-node validate ${process.pid}`);
  t.after(() => tx.destroy());

  assert.throws(() => tx.send(), TypeError);
  assert.throws(() => tx.send({ type: 99 }), RangeError);
  assert.throws(() => tx.send(video({ frameRateN: 0 })), /frameRateN/);
  assert.throws(() => tx.send(video({ frameRateD: -1 })), /frameRateN/);
  assert.throws(() => tx.send(video({ width: 0 })), /width/);
  assert.throws(() => tx.send(video({ codec: undefined })), /codec/);
  assert.throws(() => tx.send(video({ data: new Uint8Array(10) })), /stride \* height/);
  assert.throws(() => tx.send(video({ data: 'pixels' })), TypeError);
  assert.throws(() => tx.send(video({ width: '16' })), TypeError);
  assert.throws(() => tx.send(video({ frameMetadata: 42 })), TypeError);
  assert.throws(() => tx.send({ type: FrameType.Audio, sampleRate: 48000, channels: 2, samplesPerChannel: 480, data: new Float32Array(10) }), /samplesPerChannel/);
  assert.throws(() => tx.send({ type: FrameType.Metadata }), TypeError);

  // Every accepted kind of byte container.
  for (const data of [Buffer.alloc(1024), new Uint8Array(1024), new Uint32Array(256), new DataView(new ArrayBuffer(1024)), new ArrayBuffer(1024)]) {
    assert.equal(typeof await tx.send(video({ data })), 'number');
  }
  assert.equal(typeof await tx.sendMetadata('<test/>'), 'number');
});

test('receiver only sends metadata frames', (t) => {
  const rx = new Receiver('omt://127.0.0.1:1');
  t.after(() => rx.destroy());
  assert.throws(() => rx.sendMetadata(video()), RangeError);
  assert.equal(typeof rx.sendMetadata('<test/>'), 'number');
});

test('destroyed instances throw and destroy is idempotent', () => {
  const tx = new Sender(`omt-node destroyed ${process.pid}`);
  assert.equal(tx.destroyed, false);
  tx.destroy();
  tx.destroy();
  assert.equal(tx.destroyed, true);
  assert.throws(() => tx.address, /destroyed/);
  assert.throws(() => tx.send(video()), /destroyed/);

  const rx = new Receiver('omt://127.0.0.1:1');
  rx[Symbol.dispose]();
  assert.equal(rx.destroyed, true);
  assert.throws(() => rx.receive(), /destroyed/);
  assert.throws(() => rx.setTally({ program: true }), /destroyed/);
});

test('argument types are checked', () => {
  assert.throws(() => new Sender(42), TypeError);
  assert.throws(() => new Receiver(), TypeError);
  const rx = new Receiver('omt://127.0.0.1:1');
  try {
    assert.throws(() => rx.receive('soon'), TypeError);
    assert.throws(() => rx.receive(-1), RangeError);
  } finally {
    rx.destroy();
  }
});

test('getAddresses returns strings', () => {
  const addresses = omt.getAddresses();
  assert.ok(Array.isArray(addresses));
  for (const a of addresses) assert.equal(typeof a, 'string');
});

test('VideoFlags combine as a bitmask', () => {
  assert.equal(VideoFlags.Alpha | VideoFlags.PreMultiplied, 6);
});

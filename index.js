import { createRequire } from 'node:module';

const require = createRequire(import.meta.url);

let binding = null;
let loadError = null;
try {
  binding = require('./build/Release/omt.node');
} catch (err) {
  loadError = err;
}

// ============================================================
// Enums (values from libomt.h)
// ============================================================

export const FrameType = Object.freeze({ None: 0, Metadata: 1, Video: 2, Audio: 4 });

const fourCC = (s) => s.charCodeAt(0) | (s.charCodeAt(1) << 8) | (s.charCodeAt(2) << 16) | (s.charCodeAt(3) << 24);

export const Codec = Object.freeze({
  VMX1: fourCC('VMX1'),
  FPA1: fourCC('FPA1'),
  UYVY: fourCC('UYVY'),
  YUY2: fourCC('YUY2'),
  BGRA: fourCC('BGRA'),
  NV12: fourCC('NV12'),
  YV12: fourCC('YV12'),
  UYVA: fourCC('UYVA'),
  P216: fourCC('P216'),
  PA16: fourCC('PA16'),
});

export const Quality = Object.freeze({ Default: 0, Low: 1, Medium: 50, High: 100 });

export const ColorSpace = Object.freeze({ Undefined: 0, BT601: 601, BT709: 709 });

export const VideoFlags = Object.freeze({
  None: 0,
  Interlaced: 1,
  Alpha: 2,
  PreMultiplied: 4,
  Preview: 8,
  HighBitDepth: 16,
});

export const PreferredVideoFormat = Object.freeze({
  UYVY: 0,
  UYVYorBGRA: 1,
  BGRA: 2,
  UYVYorUYVA: 3,
  UYVYorUYVAorP216orPA16: 4,
  P216: 5,
});

export const ReceiveFlags = Object.freeze({ None: 0, Preview: 1, IncludeCompressed: 2, CompressedOnly: 4 });

const ALL_FRAME_TYPES = FrameType.Video | FrameType.Audio | FrameType.Metadata;

// ============================================================
// Native addon access
// ============================================================

/** Whether the native addon loaded on this platform. */
export const isSupported = () => binding !== null;

function native() {
  if (binding) return binding;
  const err = new Error(
    `openmediatransport is not available on ${process.platform}-${process.arch}: ` +
    `supported platforms are macOS, Windows (x64, arm64) and Linux (x64, arm64).`,
    { cause: loadError },
  );
  err.code = 'ERR_OMT_UNSUPPORTED';
  throw err;
}

const metadataFrame = (xml) => ({ type: FrameType.Metadata, data: xml });

// ============================================================
// Receiver
// ============================================================

export class Receiver {
  #instance;

  /**
   * @param {string} address - Full discovery name or omt://hostname:port URL
   * @param {number} [frameTypes] - Bitmask of FrameType values to receive
   * @param {number} [format] - Preferred uncompressed video format (PreferredVideoFormat)
   * @param {number} [flags] - ReceiveFlags bitmask
   */
  constructor(address, frameTypes = ALL_FRAME_TYPES, format = PreferredVideoFormat.UYVY, flags = ReceiveFlags.None) {
    const inst = native().receiveCreate(address, frameTypes, format, flags);
    if (!inst) throw new Error(`Failed to create a receiver for "${address}"`);
    this.#instance = inst;
  }

  /**
   * Disconnect and release resources. Safe to call more than once. Pending
   * receive() and getTally() calls finish (at the latest when their timeout
   * runs out) before the native receiver is released.
   */
  destroy() {
    if (this.#instance) {
      binding.receiveDestroy(this.#instance);
      this.#instance = null;
    }
  }

  /** Whether destroy() has been called. */
  get destroyed() { return !this.#instance; }

  [Symbol.dispose]() { this.destroy(); }

  #alive() {
    if (!this.#instance) throw new Error('Receiver has been destroyed');
    return this.#instance;
  }

  /**
   * Wait for the next frame.
   * @param {number} [timeoutMs] - Max wait time in milliseconds
   * @param {number} [frameTypes] - Frame types to accept (defaults to all)
   * @returns {Promise<object|null>} The frame, or null on timeout
   */
  receive(timeoutMs = 1000, frameTypes = ALL_FRAME_TYPES) {
    return binding.receive(this.#alive(), frameTypes, timeoutMs);
  }

  /**
   * Send a metadata frame to the sender.
   * @param {string|object} metadata - XML string, or a metadata frame object
   * @returns {number}
   */
  sendMetadata(metadata) {
    const frame = typeof metadata === 'string' ? metadataFrame(metadata) : metadata;
    return binding.receiveSend(this.#alive(), frame);
  }

  /**
   * Report tally state to the sender.
   * @param {{ preview: boolean|number, program: boolean|number }} tally
   */
  setTally(tally) {
    binding.receiveSetTally(this.#alive(), tally);
  }

  /**
   * Wait for a tally change from the sender.
   * @param {number} [timeoutMs]
   * @returns {Promise<{ changed: number, tally: { preview: number, program: number } }>}
   */
  getTally(timeoutMs = 1000) {
    return binding.receiveGetTally(this.#alive(), timeoutMs);
  }

  /**
   * Change receive flags (e.g. switch to or from preview mode).
   * @param {number} flags - ReceiveFlags bitmask
   */
  setFlags(flags) {
    binding.receiveSetFlags(this.#alive(), flags);
  }

  /**
   * Suggest an encoding quality to the sender.
   * @param {number} quality - Quality enum value
   */
  setSuggestedQuality(quality) {
    binding.receiveSetSuggestedQuality(this.#alive(), quality);
  }

  /** @returns {{ productName: string, manufacturer: string, version: string }} */
  getSenderInformation() {
    return binding.receiveGetSenderInformation(this.#alive());
  }

  /** @returns {object} Video statistics */
  getVideoStatistics() {
    return binding.receiveGetVideoStatistics(this.#alive());
  }

  /** @returns {object} Audio statistics */
  getAudioStatistics() {
    return binding.receiveGetAudioStatistics(this.#alive());
  }
}

// ============================================================
// Sender
// ============================================================

export class Sender {
  #instance;

  /**
   * @param {string} name - Source name (without hostname)
   * @param {number} [quality] - Encoding quality (Quality enum)
   */
  constructor(name, quality = Quality.Default) {
    const inst = native().sendCreate(name, quality);
    if (!inst) throw new Error(`Failed to create sender "${name}"`);
    this.#instance = inst;
  }

  /**
   * Stop sending and release resources. Safe to call more than once. Frames
   * already passed to send() are still delivered before the native sender
   * is released.
   */
  destroy() {
    if (this.#instance) {
      binding.sendDestroy(this.#instance);
      this.#instance = null;
    }
  }

  /** Whether destroy() has been called. */
  get destroyed() { return !this.#instance; }

  [Symbol.dispose]() { this.destroy(); }

  #alive() {
    if (!this.#instance) throw new Error('Sender has been destroyed');
    return this.#instance;
  }

  /** Discovery address in "HOSTNAME (NAME)" format. */
  get address() {
    return binding.sendGetAddress(this.#alive());
  }

  /** Number of receiver connections (each receiver opens one for video/metadata and one for audio). */
  get connections() {
    return binding.sendConnections(this.#alive());
  }

  /**
   * Send a frame to all connected receivers. Encoding runs off the main
   * thread; frames are sent in the order send() was called. Do not modify
   * frame.data until the promise settles.
   * @param {object} frame
   * @returns {Promise<number>}
   */
  send(frame) {
    return binding.send(this.#alive(), frame);
  }

  /**
   * Send a metadata frame (an XML string) to all connected receivers.
   * @param {string} xml
   * @returns {Promise<number>}
   */
  sendMetadata(xml) {
    return this.send(metadataFrame(xml));
  }

  /**
   * Wait for a metadata frame from a receiver.
   * @param {number} [timeoutMs]
   * @returns {Promise<object|null>}
   */
  receive(timeoutMs = 1000) {
    return binding.sendReceive(this.#alive(), timeoutMs);
  }

  /**
   * Wait for a tally change across all connected receivers.
   * @param {number} [timeoutMs]
   * @returns {Promise<{ changed: number, tally: { preview: number, program: number } }>}
   */
  getTally(timeoutMs = 1000) {
    return binding.sendGetTally(this.#alive(), timeoutMs);
  }

  /** @param {{ productName?: string, manufacturer?: string, version?: string }} info */
  setSenderInformation(info) {
    binding.sendSetSenderInformation(this.#alive(), info);
  }

  /**
   * Add XML metadata sent to every receiver when it connects.
   * @param {string} metadata
   */
  addConnectionMetadata(metadata) {
    binding.sendAddConnectionMetadata(this.#alive(), metadata);
  }

  /** Remove all connection metadata. */
  clearConnectionMetadata() {
    binding.sendClearConnectionMetadata(this.#alive());
  }

  /**
   * Redirect receivers to a different address.
   * @param {string|null} newAddress - null disables the redirect
   */
  setRedirect(newAddress) {
    binding.sendSetRedirect(this.#alive(), newAddress);
  }

  /** @returns {object} Video statistics */
  getVideoStatistics() {
    return binding.sendGetVideoStatistics(this.#alive());
  }

  /** @returns {object} Audio statistics */
  getAudioStatistics() {
    return binding.sendGetAudioStatistics(this.#alive());
  }
}

// ============================================================
// Utility
// ============================================================

/** @returns {string[]} Sources currently discovered on the network */
export const getAddresses = () => native().discoveryGetAddresses();

/**
 * Override the log file path. Pass null to disable file logging.
 * @param {string|null} filename
 */
export const setLoggingFilename = (filename) => native().setLoggingFilename(filename);

/** Process-scoped settings that override ~/.OMT/settings.xml for this run. */
export const settings = Object.freeze({
  getString:  (name)        => native().settingsGetString(name),
  setString:  (name, value) => native().settingsSetString(name, value),
  getInteger: (name)        => native().settingsGetInteger(name),
  setInteger: (name, value) => native().settingsSetInteger(name, value),
});

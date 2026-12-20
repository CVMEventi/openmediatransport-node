# openmediatransport

Node.js bindings for [Open Media Transport](https://github.com/openmediatransport) (OMT): send and receive video, audio and metadata over the network, and discover sources.

Used by [CVM Eventi Countdown](https://github.com/CVMEventi/Countdown).

```sh
npm install openmediatransport
```

The package bundles libomt 1.0.0.19 and its VMX codec for each platform and builds the addon on install, so a C++ toolchain is needed (Xcode command line tools, Visual Studio Build Tools, or `build-essential`).

## Requirements

| Platform | Architectures | Notes |
|---|---|---|
| macOS 12 or later | x64, arm64 | |
| Windows 10 or later | x64, arm64 | |
| Linux with glibc 2.34 or later | x64, arm64 | e.g. Ubuntu 22.04, Debian 12, Fedora 35. Needs Avahi: `libavahi-client3` and a running `avahi-daemon` (`avahi-libs` and `avahi` on Fedora) |

Node.js 20 or later, or Electron (the addon uses Node-API, so no rebuild per Electron version is needed beyond the install-time build).

On Linux, libomt aborts the process if the Avahi daemon is not running. This package checks before libomt's discovery starts and throws an error with code `ERR_OMT_NO_AVAHI` instead.

On other platforms or architectures the install skips the build. Importing still works, `isSupported()` returns `false`, and everything except the enums throws an error with code `ERR_OMT_UNSUPPORTED`.

## Sending

```js
import { Sender, FrameType, Codec, VideoFlags } from 'openmediatransport';

const tx = new Sender('Camera 1');
console.log(tx.address); // "HOSTNAME (Camera 1)"

await tx.send({
  type: FrameType.Video,
  codec: Codec.BGRA,
  flags: VideoFlags.Alpha,
  width: 1920,
  height: 1080,
  stride: 1920 * 4,
  frameRateN: 30,
  frameRateD: 1,
  data: pixels, // Buffer, TypedArray, DataView or ArrayBuffer
});

await tx.sendMetadata('<status live="true"/>');
tx.destroy();
```

`send()` validates the frame, then encodes and sends it on a background thread and resolves with the number of bytes sent. Each sender has one thread per frame type, so:

- frames of one type are sent in the order `send()` was called;
- with generated timestamps (the default, `timestamp: -1n`), libomt paces each stream to its rate: sending video faster than `frameRateN / frameRateD` makes each call wait for its slot, without holding up audio;
- the frame's data must not change until the promise settles.

To send at a steady rate, `await` each send in a loop. To send when something changes, skip a frame while the previous send is still pending.

Audio is planar 32-bit float (`Codec.FPA1`): `channels * samplesPerChannel * 4` bytes.

## Receiving

```js
import { Receiver, FrameType, PreferredVideoFormat, getAddresses } from 'openmediatransport';

const [address] = getAddresses();
const rx = new Receiver(address, FrameType.Video | FrameType.Metadata, PreferredVideoFormat.BGRA);

while (running) {
  const frame = await rx.receive(1000); // null on timeout
  if (frame?.type === FrameType.Video) show(frame.data, frame.width, frame.height);
  if (frame?.type === FrameType.Metadata) console.log(frame.metadata);
}
rx.destroy();
```

Each pending `receive()`, `getTally()` and `Sender.receive()` occupies a thread of libuv's pool (4 threads by default; set `UV_THREADPOOL_SIZE` to raise it) until a frame arrives or the timeout runs out.

## Destroying

`destroy()` returns immediately and is safe to call more than once. The native sender or receiver is released once no call is using it: pending receives finish (at the latest at their timeout), and frames already passed to `send()` are still sent. Both classes support `using`. Instances that are never destroyed are released when garbage collected.

## API

See [index.d.ts](index.d.ts) for the full API and [examples/](examples/) for runnable examples (`node examples/loopback.js` sends and receives in one process).

- `new Sender(name, quality?)`: `send(frame)`, `sendMetadata(xml)`, `receive(timeoutMs?)`, `getTally(timeoutMs?)`, `setSenderInformation(info)`, `addConnectionMetadata(xml)`, `clearConnectionMetadata()`, `setRedirect(address)`, `getVideoStatistics()`, `getAudioStatistics()`, `address`, `connections`, `destroy()`, `destroyed`
- `new Receiver(address, frameTypes?, format?, flags?)`: `receive(timeoutMs?, frameTypes?)`, `sendMetadata(xml)`, `setTally({ program, preview })`, `getTally(timeoutMs?)`, `setFlags(flags)`, `setSuggestedQuality(quality)`, `getSenderInformation()`, `getVideoStatistics()`, `getAudioStatistics()`, `destroy()`, `destroyed`
- `getAddresses()`, `setLoggingFilename(path | null)`, `settings.{get,set}{String,Integer}(name, value)`, `isSupported()`
- Enums: `FrameType`, `Codec`, `Quality`, `ColorSpace`, `VideoFlags`, `PreferredVideoFormat`, `ReceiveFlags`

libomt logs to `~/.OMT/logs` (`C:\ProgramData\OMT\logs` on Windows), which is the first place to look when a sender or receiver cannot be created.

## Changes in 0.1.1

- libomt and libvmx 1.0.0.19 (from 1.0.0.14). Upstream fixes include a memory leak for every sender and receiver created, macOS discovery leaks and possible deadlocks, Windows receive stalls, and VMX codec hardening against malformed data.
- The Linux libraries are now built on Ubuntu 22.04, so they load on glibc 2.34 and later (Ubuntu 22.04, Debian 12) instead of 2.38.

## Changes in 0.1.0

- `Sender.send()` returns a promise and no longer blocks the event loop.
- Metadata frames carry their XML in `data` (a string), as libomt expects. Received metadata frames have it in `metadata`. Before, metadata sent with `frameMetadata` arrived empty; that form is still accepted.
- New: `Sender.sendMetadata(xml)`, `Receiver.sendMetadata(xml)` with a string, `destroyed`, `isSupported()`.
- Frames are validated: invalid ones throw a `TypeError` or `RangeError` instead of reaching libomt. A frame rate of 0 used to block forever.
- `destroy()` no longer frees a sender or receiver while a background call is still using it.
- On Windows the addon loads the VMX codec next to itself, so applications no longer need to copy `libvmx.dll` next to their executable.
- On Linux a missing Avahi daemon throws `ERR_OMT_NO_AVAHI` instead of aborting the process.
- The enums are plain frozen objects available on every platform.
- Requires Node.js 20 or later, and macOS 12 or later.

## Bundled libraries

The macOS and Windows libraries come from the upstream [binary release](https://github.com/openmediatransport/libomtnet/releases). Upstream publishes no Linux binaries: `scripts/linux-libs/build.sh` builds them from the release's sources in Ubuntu 22.04 containers (needs Docker), with the commits it uses pinned at the top of the script.

## Development

```sh
npm install        # builds; in a git checkout every platform's libraries are kept
npm test           # unit tests and loopback tests (set OMT_SKIP_LOOPBACK=1 to skip those)
npm run typecheck
```

## License

MIT. The bundled libomt and libvmx libraries are MIT-licensed by the Open Media Transport Contributors: see [LICENSE](LICENSE).

// Compiled by `npm run typecheck`, never run: checks that index.d.ts describes typical use.
import {
  Sender, Receiver, FrameType, Codec, VideoFlags, PreferredVideoFormat, ReceiveFlags, Quality,
  isSupported, getAddresses, settings, type MediaFrame, type ReceivedFrame,
} from 'openmediatransport';

async function check(): Promise<void> {
  const ok: boolean = isSupported();
  const sources: string[] = getAddresses();
  settings.setInteger('NetworkPortStart', 6400);

  using tx = new Sender('Types', Quality.High);
  const frame: MediaFrame = {
    type: FrameType.Video,
    codec: Codec.BGRA,
    flags: VideoFlags.Alpha | VideoFlags.PreMultiplied,
    width: 1920,
    height: 1080,
    stride: 1920 * 4,
    frameRateN: 30,
    frameRateD: 1,
    data: new Uint8Array(1920 * 1080 * 4),
    frameMetadata: '<n>1</n>',
  };
  const sent: number = await tx.send(frame);
  await tx.sendMetadata('<hello/>');
  const destroyed: boolean = tx.destroyed;
  const connections: number = tx.connections;

  const rx = new Receiver(tx.address, FrameType.Video | FrameType.Metadata, PreferredVideoFormat.BGRA, ReceiveFlags.None);
  const received: ReceivedFrame | null = await rx.receive(100);
  if (received?.type === FrameType.Metadata) {
    const xml: string | undefined = received.metadata;
  }
  const bytes: Buffer | null = received?.data ?? null;
  rx.setTally({ program: true });
  rx.sendMetadata('<reply/>');
  const { tally } = await rx.getTally();
  const program: number = tally.program;
  rx.destroy();

  // @ts-expect-error send() returns a promise
  const wrong: number = tx.send(frame);
}

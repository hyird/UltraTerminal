import { ultraterimal } from "../../generated/session";
import type { DesktopGrant } from "../../modules/sessions/session.types";
import type { DesktopAudioConfiguration } from "./audio.session";

export const maximumAudioFrameBytes = 65536;

export function wireInteger(
  raw: number | { toString(): string } | null | undefined,
  minimum = 0,
): number {
  const value =
    raw === null || raw === undefined
      ? 0
      : typeof raw === "number"
        ? raw
        : Number(raw.toString());
  if (!Number.isSafeInteger(value) || value < minimum)
    throw new Error("桌面消息计数无效");
  return value;
}

export function desktopDuration(milliseconds: number): number {
  return Math.min(60000000, Math.max(0, Math.round(milliseconds * 1000)));
}

export interface ValidatedDesktopProbe {
  nonce: number;
  acceptedResponseNonce: number;
  resetInput: boolean;
}

export function validateDesktopProbe(
  raw: ultraterimal.wire.IDesktopProbe,
  generationId: number,
  frameId: number,
  baseFrameId: number,
  lastProbeNonce: number,
  lastAcceptedResponseNonce: number,
): ValidatedDesktopProbe {
  const nonce = wireInteger(raw.nonce, 1);
  const acceptedResponseNonce = wireInteger(raw.acceptedResponseNonce);
  if (
    nonce > 0xffffffff ||
    nonce <= lastProbeNonce ||
    acceptedResponseNonce >= nonce ||
    acceptedResponseNonce < lastAcceptedResponseNonce ||
    generationId ||
    frameId ||
    baseFrameId
  )
    throw new Error("Invalid desktop liveness probe");
  return {
    nonce,
    acceptedResponseNonce,
    resetInput: !!raw.resetInput,
  };
}

export function validateAudioConfig(
  raw: ultraterimal.wire.IAudioConfig,
  generationId: number,
  frameId: number,
  baseFrameId: number,
): DesktopAudioConfiguration {
  if (generationId || frameId || baseFrameId)
    throw new Error("Invalid audio config");
  const available = !!raw.available;
  const codec = raw.codec ?? "";
  const sampleRate = raw.sampleRate ?? 0;
  const channels = raw.channels ?? 0;
  if (
    available &&
    (codec !== "opus" || sampleRate !== 48000 || channels < 1 || channels > 2)
  )
    throw new Error("Unsupported audio config");
  return { available, codec, sampleRate, channels };
}

export interface ValidatedAudioFrame {
  data: Uint8Array;
  timestampMicroseconds: number;
}

export function validateAudioFrame(
  raw: ultraterimal.wire.IAudioFrame,
  generationId: number,
  frameId: number,
  baseFrameId: number,
): ValidatedAudioFrame {
  if (generationId || frameId || baseFrameId)
    throw new Error("Invalid audio frame");
  const data = raw.data;
  if (!data || !data.length || data.length > maximumAudioFrameBytes)
    throw new Error("Invalid audio frame payload");
  const timestampMicroseconds = wireInteger(raw.timestampMicroseconds);
  return { data, timestampMicroseconds };
}

export interface ValidatedVideoConfig {
  width: number;
  height: number;
  codec: string;
  desktopOptimizationContract: number;
  continuousFrames: boolean;
  sessionFeatures: number;
  displayModes: { width: number; height: number }[];
}

export function validateVideoConfig(
  raw: ultraterimal.wire.IVideoConfig,
  generationId: number,
  currentGeneration: number,
  frameId: number,
  baseFrameId: number,
): ValidatedVideoConfig {
  const width = wireInteger(raw.width, 1);
  const height = wireInteger(raw.height, 1);
  const codec = raw.codec ?? "";
  const rawModes = raw.displayModes ?? [];
  if (rawModes.length > 128) throw new Error("Invalid display modes");
  const displayModes: { width: number; height: number }[] = [];
  for (const mode of rawModes) {
    const modeWidth = mode.width ?? 0;
    const modeHeight = mode.height ?? 0;
    if (
      !Number.isInteger(modeWidth) ||
      !Number.isInteger(modeHeight) ||
      modeWidth < 16 ||
      modeHeight < 16 ||
      modeWidth > 4096 ||
      modeHeight > 2160 ||
      modeWidth % 2 ||
      modeHeight % 2
    )
      throw new Error("Invalid display modes");
    displayModes.push({ width: modeWidth, height: modeHeight });
  }
  if (
    wireInteger(generationId, 1) <= currentGeneration ||
    frameId ||
    baseFrameId ||
    width > 16384 ||
    height > 16384 ||
    width * height > 33554432 ||
    !/^avc1\.[0-9a-f]{6}$/i.test(codec)
  )
    throw new Error("Invalid video configuration");
  const sessionFeatures = wireInteger(raw.sessionCapabilities?.features ?? 0);
  return {
    width,
    height,
    codec,
    desktopOptimizationContract: raw.desktopOptimizationContract ?? 0,
    continuousFrames: !!raw.continuousFrames,
    sessionFeatures,
    displayModes,
  };
}

// A request is not activation: only a subsequent VideoConfig barrier can
// activate the exact three-party contract. Unknown versions are legacy.
export class DesktopVideoContract {
  private control = 0;
  private video = 0;
  private agent = 0;
  private requested = false;

  ready(purpose: DesktopGrant["purpose"], contract: number): void {
    if (purpose === ultraterimal.wire.ChannelPurpose.DESKTOP_INPUT)
      this.control = contract;
    else this.video = contract;
  }

  configure(contract: number): boolean {
    const active =
      this.requested &&
      this.control === 2 &&
      this.video === 2 &&
      contract === 2;
    this.agent = contract;
    return active;
  }

  request(): number {
    const contract =
      this.control === 2 && this.video === 2 && this.agent === 2 ? 2 : 0;
    this.requested = contract === 2;
    return contract;
  }
}

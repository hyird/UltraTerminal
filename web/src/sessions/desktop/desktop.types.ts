export interface DesktopPerformance {
  framesPerSecond: number;
  decodeMilliseconds: number | null;
  pendingFrames: number;
  bufferedBytes: number;
  receivedQueueBytes: number;
  firstFrameMilliseconds: number | null;
  width: number;
  height: number;
  codec: string;
}

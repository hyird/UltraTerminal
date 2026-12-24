import { listDeviceFiles, type DeviceFileList } from "./files.api";

// Keep only the start of each visited page, not its entries. Going back
// re-reads that page and follows its current cursor if the directory changed.
interface PageStart {
  path: string;
  number: number;
  after?: string;
  previous?: PageStart;
}

export type DirectoryTarget = string | PageStart;

export interface DirectoryPage {
  listing: DeviceFileList;
  number: number;
  previous?: PageStart;
  next?: PageStart;
}

export async function readDirectoryPage(
  deviceId: string,
  sessionId: string,
  target: DirectoryTarget,
  signal?: AbortSignal,
): Promise<DirectoryPage> {
  const first = typeof target === "string";
  const listing = await listDeviceFiles(
    deviceId,
    sessionId,
    first ? target : target.path,
    first ? undefined : target.after,
    signal,
  );
  const start: PageStart = first
    ? { path: listing.normalizedPath, number: 1 }
    : target;
  if (listing.normalizedPath !== start.path) {
    throw new Error("目录路径已改变，请刷新后重试");
  }
  const page: DirectoryPage = {
    listing,
    number: start.number,
    previous: start.previous,
  };
  if (listing.nextCursor) {
    page.next = {
      path: start.path,
      number: start.number + 1,
      after: listing.nextCursor,
      previous: start,
    };
  }
  return page;
}

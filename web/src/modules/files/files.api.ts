import {
  ApiError,
  authEvents,
  boolField,
  jsonRequest,
  numberField,
  record,
  text,
  xsrfToken,
} from "../../lib/http";
import type { DevicePlatform } from "../devices/device.types";

export interface DeviceFileEntry {
  name: string;
  directory: boolean;
  size: number;
  modifiedUnixSeconds: number;
}

export interface DeviceFileList {
  normalizedPath: string;
  parentPath: string;
  nextCursor?: string;
  entries: DeviceFileEntry[];
}

export interface DeviceFileStat {
  exists: boolean;
  directory: boolean;
  size: number;
  name: string;
}

export interface DeviceFileUploadResult {
  filename: string;
  bytesTransferred: number;
}

export interface ActiveUploadHandle {
  promise: Promise<DeviceFileUploadResult>;
  abort: () => void;
}

const utf8 = new TextEncoder();

function fileText(value: unknown, maxBytes: number): string {
  const result = text(value);
  if (
    !result.isWellFormed() ||
    result.includes("\0") ||
    (result.length * 3 > maxBytes && utf8.encode(result).length > maxBytes)
  ) {
    throw new Error("服务器目录字段错误");
  }
  return result;
}

function entryName(value: unknown): string {
  const name = fileText(value, 512);
  if (!name || name === "." || name === ".." || name.includes("/")) {
    throw new Error("服务器目录项名称错误");
  }
  return name;
}

type FileKey = Pick<DeviceFileEntry, "name" | "directory">;

function foldAscii(code: number): number {
  return code >= 65 && code <= 90 ? code + 32 : code;
}

// UTF-8 byte order follows Unicode scalar order, not JS's UTF-16 order.
// Fold only ASCII capitals and use the original spelling to break ties.
function precedes(left: FileKey, right: FileKey): boolean {
  if (left.directory !== right.directory) return left.directory;
  let tie = 0;
  for (let i = 0; ; i++) {
    const a = left.name.codePointAt(i);
    const b = right.name.codePointAt(i);
    if (a === undefined || b === undefined) {
      return (left.name.length - right.name.length || tie) < 0;
    }
    const order = foldAscii(a) - foldAscii(b);
    if (order !== 0) return order < 0;
    tie ||= a - b;
  }
}

export async function listDeviceFiles(
  deviceId: string,
  sessionId: string,
  path: string,
  after = "",
  signal?: AbortSignal,
): Promise<DeviceFileList> {
  const query = new URLSearchParams({
    device_id: deviceId,
    session_id: sessionId,
    path,
  });
  let previous: FileKey | undefined;
  if (after) {
    if (!/^[df]:/.test(after)) throw new Error("目录分页游标错误");
    previous = { directory: after[0] === "d", name: entryName(after.slice(2)) };
    query.set("after", after);
  }
  const raw = record(
    await jsonRequest(
      `/api/devices/files/list?${query.toString()}`,
      undefined,
      signal,
    ),
  );
  signal?.throwIfAborted();
  if (!Array.isArray(raw.entries) || "truncated" in raw) {
    throw new Error("服务器目录格式错误");
  }
  const entries: DeviceFileEntry[] = [];
  for (const value of raw.entries) {
    const item = record(value);
    const entry = {
      name: entryName(item.name),
      directory: boolField(item.directory),
      size: numberField(item.size, false),
      modifiedUnixSeconds: numberField(item.modified_unix_seconds),
    };
    if (!Number.isInteger(entry.size) || entry.size < 0) {
      throw new Error("服务器文件大小错误");
    }
    if (previous && !precedes(previous, entry)) {
      throw new Error("服务器目录分页顺序错误");
    }
    entries.push(entry);
    previous = entry;
  }
  const nextCursor =
    raw.next_cursor === undefined ? undefined : text(raw.next_cursor);
  if (nextCursor !== undefined) {
    const last = entries.at(-1);
    if (!last || nextCursor !== `${last.directory ? "d" : "f"}:${last.name}`) {
      throw new Error("服务器目录分页游标错误");
    }
  }
  return {
    normalizedPath: fileText(raw.normalized_path, 4096),
    parentPath: fileText(raw.parent_path, 4096),
    nextCursor,
    entries,
  };
}

export async function statDeviceFile(
  deviceId: string,
  sessionId: string,
  path: string,
  signal?: AbortSignal,
): Promise<DeviceFileStat> {
  const query = new URLSearchParams({
    device_id: deviceId,
    session_id: sessionId,
    path,
  });
  const raw = record(
    await jsonRequest(
      `/api/devices/files/stat?${query.toString()}`,
      undefined,
      signal,
    ),
  );
  return {
    exists: boolField(raw.exists),
    directory: boolField(raw.directory),
    size: numberField(raw.size, false),
    name: text(raw.name),
  };
}

export function deviceFileDownloadUrl(
  deviceId: string,
  sessionId: string,
  path: string,
): string {
  const query = new URLSearchParams({
    device_id: deviceId,
    session_id: sessionId,
    path,
  });
  return `/api/devices/files/download?${query.toString()}`;
}

export function joinRemotePath(
  base: string,
  name: string,
  platform: DevicePlatform = "windows-x64",
): string {
  if (platform === "linux-x64") {
    if (!base || base === "/") return `/${name}`;
    return base.endsWith("/") ? `${base}${name}` : `${base}/${name}`;
  }
  if (!base) return name;
  return base.endsWith("\\") ? `${base}${name}` : `${base}\\${name}`;
}

export function uploadDeviceFile(
  deviceId: string,
  sessionId: string,
  targetPath: string,
  file: File,
  overwrite: boolean,
  onProgress?: (loaded: number, total: number) => void,
): ActiveUploadHandle {
  const xhr = new XMLHttpRequest();
  const query = new URLSearchParams({
    device_id: deviceId,
    session_id: sessionId,
    path: targetPath,
    overwrite: overwrite ? "1" : "0",
  });
  const promise = new Promise<DeviceFileUploadResult>((resolve, reject) => {
    xhr.open("POST", `/api/devices/files/upload?${query.toString()}`, true);
    xhr.withCredentials = true;
    xhr.setRequestHeader("Content-Type", "application/octet-stream");
    const token = xsrfToken();
    if (token) {
      xhr.setRequestHeader("X-XSRF-TOKEN", token);
    }
    xhr.upload.onprogress = (event) => {
      if (onProgress) {
        onProgress(
          event.loaded,
          event.lengthComputable ? event.total : file.size,
        );
      }
    };
    xhr.onload = () => {
      if (xhr.status >= 200 && xhr.status < 300) {
        try {
          const parsed = record(JSON.parse(xhr.responseText));
          resolve({
            filename: text(parsed.filename),
            bytesTransferred: numberField(parsed.bytes_transferred),
          });
        } catch (error) {
          reject(
            error instanceof Error ? error : new Error("服务器响应格式错误"),
          );
        }
        return;
      }
      let code = "";
      try {
        const parsed = record(JSON.parse(xhr.responseText));
        if (typeof parsed.code === "string") code = parsed.code;
      } catch {
        /* Keep status-based fallback */
      }
      if (xhr.status === 401) {
        authEvents.dispatchEvent(new Event("expired"));
      }
      reject(new ApiError(xhr.status, code));
    };
    xhr.onerror = () => reject(new Error("网络异常，文件上传失败"));
    xhr.onabort = () => reject(new Error("文件上传已取消"));
    xhr.send(file);
  });
  return {
    promise,
    abort: () => xhr.abort(),
  };
}

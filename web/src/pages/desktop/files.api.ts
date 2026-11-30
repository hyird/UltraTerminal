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
  truncated: boolean;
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

export async function listDeviceFiles(
  deviceId: string,
  sessionId: string,
  path: string,
  signal?: AbortSignal,
): Promise<DeviceFileList> {
  const query = new URLSearchParams({
    device_id: deviceId,
    session_id: sessionId,
    path,
  });
  const raw = record(
    await jsonRequest(
      `/api/devices/files/list?${query.toString()}`,
      undefined,
      signal,
    ),
  );
  if (!Array.isArray(raw.entries)) {
    throw new Error("服务器目录格式错误");
  }
  return {
    normalizedPath: text(raw.normalized_path),
    parentPath: text(raw.parent_path),
    truncated: boolField(raw.truncated),
    entries: raw.entries.map((item) => {
      const entry = record(item);
      return {
        name: text(entry.name),
        directory: boolField(entry.directory),
        size: numberField(entry.size, false),
        modifiedUnixSeconds: numberField(entry.modified_unix_seconds, false),
      };
    }),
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

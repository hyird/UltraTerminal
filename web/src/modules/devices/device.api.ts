import { jsonRequest } from "../../lib/http";
import type { DevicePlatform } from "./device.types";
export const deviceApi = {
  grants: (id: string) =>
    jsonRequest(`/api/devices/${encodeURIComponent(id)}/grants`),
  saveGrant: (id: string, body: unknown) =>
    jsonRequest(`/api/devices/${encodeURIComponent(id)}/grants`, body),
  create: (name: string, platform: DevicePlatform = "windows-x64") =>
    jsonRequest("/api/devices/create", { name, platform }),
  enroll: (id: string, platform: string) =>
    jsonRequest("/api/enrollments", { device_id: id, platform }),
  rename: (id: string, name: string) =>
    jsonRequest("/api/devices/rename", { device_id: id, name }),
  transferOwner: (
    id: string,
    ownerId: string,
    proof: {
      current_password?: string;
      code?: string;
      telegram_proof?: string;
    },
  ) =>
    jsonRequest("/api/devices/transfer-owner", {
      device_id: id,
      owner_id: ownerId,
      ...proof,
    }),
  remove: (id: string) => jsonRequest("/api/devices/delete", { device_id: id }),
  update: (id: string) => jsonRequest("/api/devices/update", { device_id: id }),
  windowsLogin: (
    id: string,
    action: "read" | "save",
    account?: { username: string; domain: string; password: string },
  ) =>
    jsonRequest("/api/devices/windows-login", {
      device_id: id,
      action,
      ...account,
    }),
  restartPermission: (deviceId: string) =>
    jsonRequest(
      `/api/devices/restart-permission?deviceId=${encodeURIComponent(deviceId)}`,
    ),
  restart: (deviceId: string, idempotencyKey: string) =>
    jsonRequest("/api/devices/restart", { deviceId, idempotencyKey }),
};

import { StatusSession } from "../../sessions/status/status.session";
import type {
  Approval,
  SecurityProof,
  TelegramInfo,
} from "../identity/identity.types";
import { boolField, numberField, record, text } from "../../lib/http";
import { deviceApi } from "./device.api";
import {
  devicePlatform,
  parseDevice,
  verificationMethod,
} from "./device.schema";
import type { Device, DeviceGrant, DevicePlatform } from "./device.types";
export async function updateAgent(
  id: string,
): Promise<{ status: "requested" | "current"; version: string }> {
  const result = record(await deviceApi.update(id));
  if (result.status !== "requested" && result.status !== "current")
    throw new Error("更新响应格式错误");
  return { status: result.status, version: text(result.version) };
}
export type RestartStatus =
  | "requested"
  | "agent_accepted"
  | "accepted"
  | "confirmed"
  | "resolved"
  | "unknown"
  | "failed";

function restartStatus(value: unknown): RestartStatus {
  if (
    value === "requested" ||
    value === "agent_accepted" ||
    value === "accepted" ||
    value === "confirmed" ||
    value === "resolved" ||
    value === "unknown" ||
    value === "failed"
  )
    return value;
  throw new Error("重启状态格式错误");
}

export async function restartPermission(deviceId: string): Promise<boolean> {
  const item = record(await deviceApi.restartPermission(deviceId));
  return boolField(item.allowed);
}
export async function requestRestart(
  deviceId: string,
  idempotencyKey: string,
): Promise<{ id: string; status: RestartStatus }> {
  const item = record(await deviceApi.restart(deviceId, idempotencyKey));
  return { id: text(item.id), status: restartStatus(item.status) };
}
export async function windowsLogin(
  id: string,
  action: "read" | "save",
  account?: { username: string; domain: string; password: string },
): Promise<{ saved: boolean; username: string; domain: string }> {
  const result = record(await deviceApi.windowsLogin(id, action, account));
  return {
    saved: boolField(result.saved),
    username: text(result.username),
    domain: text(result.domain),
  };
}

export interface Enrollment {
  code: string;
  deviceId: string;
  platform: DevicePlatform;
  webOrigin: string;
  nativeHost: string;
  nativeAddress: string;
  nativePort: number;
}
export async function createDevice(
  name: string,
  platform: DevicePlatform = "windows-x64",
): Promise<Device> {
  return parseDevice(await deviceApi.create(name, platform));
}

export async function createEnrollment(
  id: string,
  platform: DevicePlatform,
): Promise<Enrollment> {
  const item = record(await deviceApi.enroll(id, platform));
  const resolvedPlatform = devicePlatform(item.platform ?? platform);
  const code = text(item.code);
  const deviceId = text(item.device_id);
  if (deviceId !== id || !/^d-[0-9a-f]{64}$/.test(deviceId))
    throw new Error("设备标识格式错误");
  const webOrigin = text(item.web_origin);
  const nativeHost = text(item.native_host);
  const nativeAddress = text(item.native_address);
  const nativePort = numberField(item.native_port, true);
  if (code !== "" && !/^[0-9a-f]{64}$/.test(code))
    throw new Error("注册码格式错误");
  if (!/^https:\/\/[a-zA-Z0-9.-]+(?::\d{1,5})?$/.test(webOrigin))
    throw new Error("平台地址格式错误");
  if (
    !/^[a-zA-Z0-9.-]+$/.test(nativeHost) ||
    !/^[a-zA-Z0-9.-]+$/.test(nativeAddress)
  )
    throw new Error("Agent 接入地址格式错误");
  if (nativePort < 1 || nativePort > 65535)
    throw new Error("Agent 接入端口格式错误");
  return {
    code,
    deviceId,
    platform: resolvedPlatform,
    webOrigin,
    nativeHost,
    nativeAddress,
    nativePort,
  };
}

export async function renameDevice(id: string, name: string): Promise<string> {
  const result = record(await deviceApi.rename(id, name));
  return text(result.name);
}
export async function transferDeviceOwner(
  id: string,
  ownerId: string,
  proof: SecurityProof,
): Promise<void> {
  const result = record(
    await deviceApi.transferOwner(id, ownerId, {
      current_password: proof.password,
      code: proof.code,
      telegram_proof: proof.telegram_proof,
    }),
  );
  if (text(result.id) !== id || text(result.owner_id) !== ownerId)
    throw new Error("所有者修改响应格式错误");
}
export async function deleteDevice(id: string): Promise<void> {
  const result = record(await deviceApi.remove(id));
  if (result.deleted !== true) throw new Error("设备删除未确认");
}

export function observeDevices(
  snapshot: (items: Device[]) => void,
  upsert: (item: Device) => void,
  remove: (id: string) => void,
  approvals: (items: Approval[]) => void,
  failed: (message: string) => void,
  scope: "personal" | "administration" = "personal",
  onTelegram?: (telegram: TelegramInfo) => void,
): () => void {
  const session = new StatusSession(
    (event) => {
      if (event.type === "snapshot") snapshot(event.devices);
      else if (event.type === "upsert") upsert(event.device);
      else if (event.type === "remove") remove(event.id);
      else if (event.type === "account") {
        approvals(event.approvals);
        onTelegram?.(event.telegram);
      }
    },
    failed,
    scope,
  );
  return () => session.close();
}
export async function listGrants(id: string): Promise<DeviceGrant[]> {
  const items = await deviceApi.grants(id);
  if (!Array.isArray(items)) throw new Error("授权列表格式错误");
  return items.map((entry: unknown) => {
    const item = record(entry);
    return {
      userId: text(item.user_id),
      username: text(item.username),
      connect: boolField(item.connect),
      verificationMethod: verificationMethod(item.verification_method),
    };
  });
}
export async function saveGrant(
  id: string,
  grant: DeviceGrant,
  remove = false,
): Promise<void> {
  await deviceApi.saveGrant(id, {
    username: grant.username,
    connect: grant.connect,
    verification_method: grant.verificationMethod,
    remove,
  });
}

import { boolField, nullableText, record, text } from "../../lib/http";
import type { Device, DevicePlatform } from "./device.types";

export function verificationMethod(
  value: unknown,
): Device["verificationMethod"] {
  if (value !== "direct" && value !== "telegram" && value !== "totp")
    throw new Error("连接验证方式错误");
  return value;
}

export function devicePlatform(value: unknown): DevicePlatform {
  if (value === "windows-x64" || value === "linux-x64") return value;
  throw new Error("设备平台不受支持");
}

export function parseDevice(entry: unknown): Device {
  const item = record(entry);
  const id = text(item.id);
  if (!id) throw new Error("设备标识格式错误");
  return {
    id,
    name: text(item.name),
    platform: devicePlatform(item.platform),
    agentVersion: nullableText(item.agent_version),
    online: boolField(item.online),
    canManage: boolField(item.can_manage),
    enrolled: boolField(item.enrolled),
    desktop: boolField(item.desktop),
    writeControl: boolField(item.write_control),
    captureAvailable: boolField(item.capture_available),
    terminalAvailable: boolField(item.terminal_available),
    windowsLoginAvailable: boolField(item.windows_login_available),
    verificationMethod: verificationMethod(item.verification_method),
    manageCredentials: boolField(item.manage_credentials),
    ownerUsername:
      item.owner_username === undefined ? undefined : text(item.owner_username),
    lastSeen: nullableText(item.last_seen),
  };
}

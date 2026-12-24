import { boolField, numberField, record, text } from "../../lib/http";
import type { Approval, ApprovalState, TelegramInfo } from "./identity.types";

export function telegramInfo(value: unknown): TelegramInfo {
  const item = record(value);
  return {
    botUsername: text(item.bot_username),
    telegramId: text(item.telegram_id),
  };
}

function approvalState(value: unknown): ApprovalState {
  switch (value) {
    case "pending":
    case "approved":
    case "denied":
    case "consumed":
    case "cancelled":
    case "failed":
    case "expired":
      return value;
    default:
      throw new Error("验证状态错误");
  }
}

export function parseApproval(value: unknown): Approval {
  const item = record(value);
  return {
    id: text(item.id),
    deviceId: text(item.device_id),
    state: approvalState(item.state),
    writeControl: boolField(item.write_control),
    expiresAt: numberField(item.expires_at, true),
  };
}

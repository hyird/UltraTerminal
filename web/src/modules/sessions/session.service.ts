import { ultraterimal } from "../../generated/session";
import { record, text } from "../../lib/http";
import { sessionApi } from "./session.api";
import type {
  DesktopGrant,
  DesktopSessionOptions,
  DesktopTicket,
  SessionAuthorization,
  TerminalTicket,
} from "./session.types";

const { ChannelPurpose } = ultraterimal.wire;

function ticketField(value: unknown): string {
  const field = text(value);
  if (!field) throw new Error("会话凭据格式错误");
  return field;
}

export async function openDesktopSession(
  id: string,
  options: DesktopSessionOptions,
): Promise<DesktopTicket> {
  if (!options.writeControl) throw new Error("此设备未授予连接权限");
  const item = record(await sessionApi.desktop(id, options));
  if (!Array.isArray(item.channels) || item.channels.length !== 2)
    throw new Error("会话通道格式错误");
  const channels = item.channels.map((entry: unknown): DesktopGrant => {
    const grant = record(entry);
    if (
      grant.purpose !== ChannelPurpose.DESKTOP_INPUT &&
      grant.purpose !== ChannelPurpose.DESKTOP_VIDEO
    )
      throw new Error("桌面通道类型错误");
    return {
      id: ticketField(grant.id),
      purpose: grant.purpose,
      ticket: ticketField(grant.ticket),
    };
  });
  if (
    channels[0]?.purpose === channels[1]?.purpose ||
    channels[0]?.id === channels[1]?.id
  )
    throw new Error("桌面通道重复");
  return {
    id: ticketField(item.id),
    channels,
    writeControl: options.writeControl,
  };
}

export async function openTerminalSession(
  id: string,
  options: SessionAuthorization,
): Promise<TerminalTicket> {
  const item = record(await sessionApi.terminal(id, options));
  if (!Array.isArray(item.channels) || item.channels.length !== 1)
    throw new Error("终端通道格式错误");
  const grant = record(item.channels[0]);
  if (grant.purpose !== ChannelPurpose.SSH_STREAM)
    throw new Error("终端通道类型错误");
  return {
    id: ticketField(item.id),
    channel: {
      id: ticketField(grant.id),
      purpose: grant.purpose,
      ticket: ticketField(grant.ticket),
    },
  };
}

export async function closeSession(id: string): Promise<void> {
  await sessionApi.close(id);
}

export async function sessionState(
  id: string,
): Promise<{ state: string; reason: string }> {
  const item = record(await sessionApi.state(id));
  return { state: text(item.state), reason: text(item.end_reason) };
}

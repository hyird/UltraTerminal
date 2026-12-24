import type { ultraterimal } from "../../generated/session";

export const sessionProtocolVersion = 1;
export const desktopInputContract = 2;

export interface SessionAuthorization {
  approvalId?: string;
  verificationCode?: string;
}

export interface DesktopSessionOptions extends SessionAuthorization {
  writeControl: boolean;
  preempt: boolean;
  reconnectSessionId?: string;
}

export interface DesktopGrant {
  id: string;
  purpose:
    | ultraterimal.wire.ChannelPurpose.DESKTOP_INPUT
    | ultraterimal.wire.ChannelPurpose.DESKTOP_VIDEO;
  ticket: string;
}

export interface DesktopTicket {
  id: string;
  writeControl: boolean;
  channels: DesktopGrant[];
}

export interface TerminalTicket {
  id: string;
  channel: {
    id: string;
    purpose: ultraterimal.wire.ChannelPurpose.SSH_STREAM;
    ticket: string;
  };
}

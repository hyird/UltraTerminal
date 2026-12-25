import { jsonRequest } from "../../lib/http";
import type {
  DesktopSessionOptions,
  SessionAuthorization,
} from "./session.types";

export const sessionApi = {
  desktop: (id: string, options: DesktopSessionOptions) =>
    jsonRequest("/api/sessions", {
      device_id: id,
      kind: "desktop",
      write_control: options.writeControl,
      preempt: options.preempt,
      approval_id: options.approvalId,
      verification_code: options.verificationCode,
      reconnect_session_id: options.reconnectSessionId,
    }),
  terminal: (id: string, options: SessionAuthorization) =>
    jsonRequest("/api/sessions", {
      device_id: id,
      kind: "ssh",
      write_control: true,
      preempt: false,
      approval_id: options.approvalId,
      verification_code: options.verificationCode,
    }),
  state: (id: string) => jsonRequest(`/api/sessions/${encodeURIComponent(id)}`),
  close: (id: string) =>
    jsonRequest(`/api/sessions/${encodeURIComponent(id)}/close`, {}),
};

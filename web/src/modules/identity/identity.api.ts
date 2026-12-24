import { jsonRequest } from "../../lib/http";

function requestPage(path: string, after?: string) {
  return jsonRequest(
    after === undefined ? path : `${path}?${new URLSearchParams({ after })}`,
  );
}

export const identityApi = {
  verifyTelegram: () => jsonRequest("/api/telegram/verify", {}),
  me: () => jsonRequest("/api/me"),
  login: (username: string, password: string, code?: string) =>
    jsonRequest("/api/login", { username, password, code }),
  logout: () => jsonRequest("/api/logout", {}),
  security: () => jsonRequest("/api/security"),
  changeSecurity: (body: unknown) => jsonRequest("/api/security", body),
  accounts: (after?: string) => requestPage("/api/users", after),
  create: (body: unknown) => jsonRequest("/api/users/create", body),
  update: (body: unknown) => jsonRequest("/api/users/update", body),
  telegram: () => jsonRequest("/api/telegram"),
  configure: (body: unknown) => jsonRequest("/api/telegram/configure", body),
  bind: (body: unknown) => jsonRequest("/api/telegram/bind", body),
  unbind: (body: unknown) => jsonRequest("/api/telegram/unbind", body),
  requestApproval: (id: string, writeControl: boolean) =>
    jsonRequest("/api/approvals", {
      device_id: id,
      write_control: writeControl,
    }),
  cancelApproval: (id: string) => jsonRequest("/api/approvals/cancel", { id }),
  tokens: (after?: string) => requestPage("/api/tokens", after),
  createToken: (body: {
    name: string;
    scopes: string[];
    device_ids?: string[];
    expires_in_days?: number | null;
  }) => jsonRequest("/api/tokens/create", body),
  revokeToken: (id: string) => jsonRequest("/api/tokens/revoke", { id }),
};

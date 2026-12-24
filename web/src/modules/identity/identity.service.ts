import {
  ApiError,
  boolField,
  nullableText,
  numberField,
  record,
  text,
} from "../../lib/http";
import { identityApi } from "./identity.api";
import { telegramInfo } from "./identity.schema";
import type {
  User,
  Account,
  SecurityInfo,
  TelegramInfo,
  SecurityProof,
  ApiToken,
  CreatedApiToken,
  TokenScope,
} from "./identity.types";
function user(value: unknown): User {
  const object = record(value);
  if (object.role !== "admin" && object.role !== "user")
    throw new Error("账号角色格式错误");
  return {
    id: text(object.id),
    username: text(object.username),
    role: object.role,
  };
}
export async function currentUser(): Promise<User | null> {
  try {
    return user(await identityApi.me());
  } catch (error) {
    if (error instanceof ApiError && error.status === 401) return null;
    throw error;
  }
}
export async function login(
  username: string,
  password: string,
  code?: string,
): Promise<User> {
  return user(await identityApi.login(username, password, code));
}
export async function logout(): Promise<void> {
  await identityApi.logout();
}

export async function securityInfo(): Promise<SecurityInfo> {
  const item = record(await identityApi.security());

  return {
    totp: boolField(item.totp),
    recoveryCodes: numberField(item.recovery_codes, true),
  };
}

export async function changeSecurity(
  action: string,
  proof: SecurityProof,
  newPassword?: string,
): Promise<{ secret: string; recoveryCodes: string[] }> {
  const item = record(
    await identityApi.changeSecurity({
      action,
      ...proof,
      new_password: newPassword,
    }),
  );

  if (!Array.isArray(item.recovery_codes)) throw new Error("恢复码格式错误");

  return {
    secret: text(item.secret),
    recoveryCodes: item.recovery_codes.map(text),
  };
}

async function listByCreation<T extends { id: string; createdAt: string }>(
  fetchPage: (after?: string) => Promise<unknown>,
  parse: (value: unknown) => T,
  order: "oldest" | "newest",
): Promise<T[]> {
  const items: T[] = [];
  let after: string | undefined;
  for (;;) {
    const page = record(await fetchPage(after));
    if (!Array.isArray(page.items)) throw new Error("列表分页格式错误");

    let lastId: string = after ?? "";
    for (const value of page.items) {
      const item = parse(value);
      if (!/^[A-Za-z0-9_-]{1,128}$/.test(item.id) || item.id <= lastId)
        throw new Error("列表分页标识错误");
      items.push(item);
      lastId = item.id;
    }
    if (page.next_cursor === undefined) break;
    if (!page.items.length || page.next_cursor !== lastId)
      throw new Error("列表分页游标错误");
    after = lastId;
  }

  // The server emits fixed-width UTC timestamps with microsecond precision.
  const direction = order === "oldest" ? 1 : -1;
  return items.sort((a, b) =>
    a.createdAt === b.createdAt
      ? 0
      : a.createdAt < b.createdAt
        ? -direction
        : direction,
  );
}

function parseAccount(value: unknown): Account {
  const item = record(value);
  return {
    ...user(item),
    disabled: boolField(item.disabled),
    totp: boolField(item.totp),
    createdAt: text(item.created_at),
  };
}

export function listAccounts(): Promise<Account[]> {
  return listByCreation(identityApi.accounts, parseAccount, "oldest");
}

export async function saveAccount(
  account: {
    id?: string;
    username?: string;
    password?: string;
    role: string;
    disabled?: boolean;
  },
  proof: SecurityProof,
): Promise<void> {
  const body = {
    ...account,
    current_password: proof.password,
    telegram_proof: proof.telegram_proof,
    code: proof.code,
  };

  if (account.id) await identityApi.update(body);
  else await identityApi.create(body);
}

export async function configureTelegram(
  token: string,
  disable: boolean,
  proof: SecurityProof,
): Promise<void> {
  await identityApi.configure({ token, disable, ...proof });
}

export async function bindTelegram(proof: SecurityProof): Promise<string> {
  const item = record(await identityApi.bind(proof));

  const url = text(item.url);

  if (!/^https:\/\/t\.me\/[A-Za-z0-9_]+\?start=[0-9a-f]{64}$/.test(url))
    throw new Error("绑定链接格式错误");

  return url;
}

export async function unbindTelegram(proof: SecurityProof): Promise<void> {
  await identityApi.unbind(proof);
}

export async function loadTelegram(): Promise<TelegramInfo> {
  return telegramInfo(await identityApi.telegram());
}

export async function verifyTelegram(): Promise<string> {
  return text(record(await identityApi.verifyTelegram()).id);
}

export async function requestApproval(
  id: string,
  writeControl: boolean,
): Promise<{ id: string; expiresAt: number; writeControl: boolean }> {
  const item = record(await identityApi.requestApproval(id, writeControl));

  if (
    typeof item.expires_at !== "number" ||
    typeof item.write_control !== "boolean"
  )
    throw new Error("验证申请格式错误");

  return {
    id: text(item.id),
    expiresAt: item.expires_at,
    writeControl: item.write_control,
  };
}

export async function cancelApproval(id: string): Promise<void> {
  await identityApi.cancelApproval(id);
}

const VALID_SCOPES: ReadonlySet<string> = new Set([
  "devices:read",
  "files:read",
  "files:write",
  "terminal:exec",
  "desktop:read",
  "desktop:input",
]);

function parseApiTokenItem(value: unknown): ApiToken {
  const item = record(value);
  if (!Array.isArray(item.scopes) || !Array.isArray(item.device_ids))
    throw new Error("令牌权限格式错误");
  const scopes = item.scopes.map(text).filter((scope): scope is TokenScope => {
    if (!VALID_SCOPES.has(scope)) throw new Error("存在未知令牌权限");
    return true;
  });
  return {
    id: text(item.id),
    name: text(item.name),
    prefix: text(item.prefix),
    scopes,
    deviceIds: item.device_ids.map(text),
    expiresAt: nullableText(item.expires_at),
    lastUsedAt: nullableText(item.last_used_at),
    createdAt: text(item.created_at),
  };
}

export function listTokens(): Promise<ApiToken[]> {
  return listByCreation(identityApi.tokens, parseApiTokenItem, "newest");
}

export async function createToken(input: {
  name: string;
  scopes: TokenScope[];
  deviceIds: string[];
  expiresInDays: number | null;
}): Promise<CreatedApiToken> {
  const item = record(
    await identityApi.createToken({
      name: input.name,
      scopes: input.scopes,
      device_ids: input.deviceIds,
      expires_in_days: input.expiresInDays,
    }),
  );
  return {
    ...parseApiTokenItem({ ...item, last_used_at: null }),
    token: text(item.token),
  };
}

export async function revokeToken(id: string): Promise<void> {
  await identityApi.revokeToken(id);
}

export function buildMcpClientConfig(origin: string, rawToken: string): string {
  const endpoint = `${origin.replace(/\/+$/, "")}/api/mcp`;
  return JSON.stringify(
    {
      mcpServers: {
        ultraterimal: {
          url: endpoint,
          headers: {
            Authorization: `Bearer ${rawToken}`,
          },
        },
      },
    },
    null,
    2,
  );
}

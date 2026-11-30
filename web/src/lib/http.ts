export const authEvents = new EventTarget();
const errorMessages: Record<string, string> = {
  security_rejected: "身份验证失败，请检查当前密码和动态验证码",
  account_rejected:
    "用户操作未完成，请检查用户名是否重复、身份验证以及管理员保护限制",
  telegram_rejected: "Telegram 操作未完成，请检查 Bot 配置、当前账号绑定状态",
  token_rejected: "令牌参数无效，请检查名称、权限范围或有效期",
  token_limit: "有效 API 令牌数量已达上限（最多 50 个）",
  device_unavailable: "设备离线或暂不具备桌面采集能力，请检查 Agent 状态",
  agent_unavailable: "Agent 离线或不支持此操作",
  desktop_input_upgrade_required:
    "设备 Agent 版本不支持当前控制协议，请先升级 Agent",
  approval_required: "请使用当前账号绑定的 Telegram 确认本次连接",
  session_rejected: "设备已有活动会话或当前连接条件不满足",
  invalid_path: "路径无效",
  not_found: "文件或目录不存在",
  permission_denied: "无权访问目标文件或目录",
  file_locked: "目标文件正在被其他程序占用",
  already_exists: "目标文件已存在",
  is_directory: "目标路径是目录，无法覆盖为文件",
  not_directory: "目标路径不是目录",
  limit_exceeded: "目录文件数或总大小超过打包上限",
  too_many_transfers: "当前并发文件传输数已达上限，请稍后再试",
  transfer_timeout: "等待设备建立文件传输连接超时",
  transfer_aborted: "文件传输已中断",
  io_failed: "文件读写失败",
};
export class ApiError extends Error {
  constructor(
    public readonly status: number,
    public readonly code = "",
  ) {
    super(
      errorMessages[code] ??
        (status === 401
          ? "登录已过期，请重新登录"
          : status === 403
            ? "操作未获授权，请检查权限、密码、验证码或 Telegram 绑定状态"
            : status === 429
              ? "操作过于频繁，请稍后重试"
              : status === 409
                ? "设备当前不可用或控制权已被占用"
                : status === 400
                  ? "输入内容不符合要求，请检查后重试"
                  : "请求失败，请稍后重试"),
    );
  }
}

export function xsrfToken(): string {
  if (typeof document === "undefined") return "";
  for (const part of document.cookie.split(";")) {
    const trimmed = part.trim();
    if (trimmed.startsWith("XSRF-TOKEN=")) {
      return decodeURIComponent(trimmed.slice("XSRF-TOKEN=".length));
    }
  }
  return "";
}

export async function jsonRequest(
  path: string,
  body?: unknown,
  signal?: AbortSignal,
): Promise<unknown> {
  const headers: Record<string, string> = {};
  if (body !== undefined) {
    headers["Content-Type"] = "application/json";
    const token = xsrfToken();
    if (token) headers["X-XSRF-TOKEN"] = token;
  }
  const timeout = AbortSignal.timeout(15000);
  const requestSignal = signal ? AbortSignal.any([timeout, signal]) : timeout;
  const response = await fetch(path, {
    method: body === undefined ? "GET" : "POST",
    credentials: "same-origin",
    headers,
    body: body === undefined ? undefined : JSON.stringify(body),
    signal: requestSignal,
  });
  if (!response.ok) {
    let code = "";
    try {
      const item = record(await response.json());
      if (typeof item.code === "string") code = item.code;
    } catch {
      /* The HTTP status remains authoritative. */
    }
    if (response.status === 401 && path !== "/api/login" && path !== "/api/me")
      authEvents.dispatchEvent(new Event("expired"));
    throw new ApiError(response.status, code);
  }
  return response.json();
}

export function record(value: unknown): Record<string, unknown> {
  if (typeof value !== "object" || value === null || Array.isArray(value))
    throw new Error("服务器响应格式错误");
  return value as Record<string, unknown>;
}

export function text(value: unknown): string {
  if (typeof value !== "string" || value.length > 4096)
    throw new Error("服务器响应字段错误");
  return value;
}

export function nullableText(value: unknown): string | null {
  if (value === null || value === undefined) return null;
  return text(value);
}

export function numberField(value: unknown, integer = true): number {
  if (
    typeof value !== "number" ||
    !Number.isFinite(value) ||
    (integer && !Number.isSafeInteger(value))
  ) {
    throw new Error("服务器数值字段错误");
  }
  return value;
}

export function boolField(value: unknown): boolean {
  if (typeof value !== "boolean") {
    throw new Error("服务器布尔字段错误");
  }
  return value;
}

export function formatLocalTime(
  value: string | number | null | undefined,
  fallback = "—",
  options?: Intl.DateTimeFormatOptions,
): string {
  if (value === null || value === undefined || value === "" || value === 0) {
    return fallback;
  }
  const date =
    typeof value === "number"
      ? new Date(value * 1000)
      : new Date(value.includes("T") ? value : value.replace(" ", "T") + "Z");
  if (Number.isNaN(date.getTime())) {
    return typeof value === "string" ? value : fallback;
  }
  return options
    ? date.toLocaleString(undefined, options)
    : date.toLocaleString();
}

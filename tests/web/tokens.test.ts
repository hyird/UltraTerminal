import { expect, spyOn, test } from "bun:test";
import { ApiError } from "../../web/src/lib/http";
import {
  buildMcpClientConfig,
  listAccounts,
  listTokens,
} from "../../web/src/modules/identity/identity.service";

test("buildMcpClientConfig normalizes trailing slash and formats Bearer config", () => {
  const json = buildMcpClientConfig(
    "https://test.a-z.xin/",
    "utm_0123456789abcdef",
  );
  expect(JSON.parse(json)).toEqual({
    mcpServers: {
      ultraterimal: {
        url: "https://test.a-z.xin/api/mcp",
        headers: {
          Authorization: "Bearer utm_0123456789abcdef",
        },
      },
    },
  });
});

const earlier = "2026-11-28T00:00:00.000001Z";
const later = "2026-11-28T00:00:00.000002Z";
const token = {
  id: "tok-1",
  name: "AI Bot",
  prefix: "utm_01234567",
  scopes: ["devices:read", "desktop:read", "desktop:input"],
  device_ids: ["d-1"],
  expires_at: null,
  last_used_at: earlier,
  created_at: earlier,
};
const account = {
  id: "u-1",
  username: "admin",
  role: "admin",
  disabled: false,
  totp: true,
  created_at: later,
};

async function withPages(responses: Response[], run: () => Promise<void>) {
  const request = spyOn(globalThis, "fetch").mockRejectedValue(
    new Error("Unexpected page request"),
  );
  for (const response of responses) request.mockResolvedValueOnce(response);
  try {
    await run();
    return request.mock.calls.map(([path]) => path);
  } finally {
    request.mockRestore();
  }
}

test("tokens follow the last visible ID and show newest first across pages", async () => {
  const paths = await withPages(
    [
      Response.json({ items: [token], next_cursor: "tok-1" }),
      Response.json({
        items: [{ ...token, id: "tok-2", created_at: later }],
      }),
    ],
    async () => {
      const parsed = await listTokens();
      expect(parsed.map((item) => item.id)).toEqual(["tok-2", "tok-1"]);
      expect(parsed[1]).toEqual({
        id: "tok-1",
        name: "AI Bot",
        prefix: "utm_01234567",
        scopes: ["devices:read", "desktop:read", "desktop:input"],
        deviceIds: ["d-1"],
        expiresAt: null,
        lastUsedAt: earlier,
        createdAt: earlier,
      });
    },
  );
  expect(paths).toEqual(["/api/tokens", "/api/tokens?after=tok-1"]);
});

test("accounts preserve oldest first and accept an empty last page", async () => {
  const paths = await withPages(
    [
      Response.json({ items: [account], next_cursor: "u-1" }),
      Response.json({
        items: [{ ...account, id: "u-2", created_at: earlier }],
        next_cursor: "u-2",
      }),
      Response.json({ items: [] }),
    ],
    async () => {
      const accounts = await listAccounts();
      expect(accounts.map((item) => item.id)).toEqual(["u-2", "u-1"]);
    },
  );
  expect(paths).toEqual([
    "/api/users",
    "/api/users?after=u-1",
    "/api/users?after=u-2",
  ]);
});

test("tokens reject malformed pages and unknown scopes without continuing", async () => {
  for (const page of [
    [token],
    { items: {} },
    { items: [token], next_cursor: "" },
    { items: [token], next_cursor: null },
    { items: [token], next_cursor: 1 },
    { items: [token], next_cursor: "tok-2" },
    { items: [], next_cursor: "tok-1" },
    { items: [token, token] },
    { items: [{ ...token, id: "" }] },
    { items: [{ ...token, scopes: ["root:all"] }] },
  ]) {
    const paths = await withPages([Response.json(page)], async () => {
      await expect(listTokens()).rejects.toThrow();
    });
    expect(paths).toEqual(["/api/tokens"]);
  }
});

test("accounts reject cyclic cursors and do not return partial results on HTTP errors", async () => {
  const first = { items: [account], next_cursor: "u-1" };
  const paths = await withPages(
    [
      Response.json(first),
      Response.json({
        items: [{ ...account, id: "u-2" }],
        next_cursor: "u-2",
      }),
      Response.json(first),
    ],
    async () => {
      await expect(listAccounts()).rejects.toThrow("列表分页");
    },
  );
  expect(paths).toEqual([
    "/api/users",
    "/api/users?after=u-1",
    "/api/users?after=u-2",
  ]);

  await withPages(
    [Response.json(first), Response.json({}, { status: 403 })],
    async () => {
      await expect(listAccounts()).rejects.toBeInstanceOf(ApiError);
    },
  );
});

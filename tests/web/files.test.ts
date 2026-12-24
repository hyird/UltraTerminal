import { expect, spyOn, test } from "bun:test";
import { ApiError } from "../../web/src/lib/http";
import {
  readDirectoryPage,
  type DirectoryPage,
  type DirectoryTarget,
} from "../../web/src/modules/files/files.service";

function entry(name: string, directory = false) {
  return {
    name,
    directory,
    size: directory ? 0 : 17,
    modified_unix_seconds: 123,
  };
}

const root = { normalized_path: "/", parent_path: "" };

async function withPages(responses: Response[], run: () => Promise<void>) {
  const request = spyOn(globalThis, "fetch").mockRejectedValue(
    new Error("Unexpected directory request"),
  );
  for (const response of responses) request.mockResolvedValueOnce(response);
  try {
    await run();
    return request.mock.calls.map(
      ([url]) => new URL(String(url), "https://example.test").searchParams,
    );
  } finally {
    request.mockRestore();
  }
}

test("directory navigation uses the normalized path and exact cursors in both directions", async () => {
  const name = "A:+ &%=文";
  const first = {
    ...root,
    entries: [entry(name, true)],
    next_cursor: `d:${name}`,
  };
  const middle = {
    ...root,
    entries: [entry("a:+ &%=文", true), entry("Readme")],
    next_cursor: "f:Readme",
  };
  const last = {
    ...root,
    entries: [entry("readme"), entry("\uE000"), entry("\u{10000}")],
  };
  const queries = await withPages(
    [first, middle, last, middle, first, first].map((page) =>
      Response.json(page),
    ),
    async () => {
      const one = await readDirectoryPage("device", "session", "");
      expect(one.previous).toBeUndefined();
      if (!one.next) throw new Error("Missing second page");
      const two = await readDirectoryPage("device", "session", one.next);
      if (!two.next) throw new Error("Missing third page");
      const three = await readDirectoryPage("device", "session", two.next);
      expect(three.number).toBe(3);
      expect(three.next).toBeUndefined();
      expect(
        [one, two, three].flatMap((page) =>
          page.listing.entries.map((item) => item.name),
        ),
      ).toEqual([name, "a:+ &%=文", "Readme", "readme", "\uE000", "\u{10000}"]);
      if (!three.previous) throw new Error("Missing previous page");
      const back = await readDirectoryPage("device", "session", three.previous);
      expect(back).toEqual(two);
      if (!back.previous) throw new Error("Missing first page");
      expect(
        await readDirectoryPage("device", "session", back.previous),
      ).toEqual(one);
      expect(await readDirectoryPage("device", "session", "/")).toEqual(one);
    },
  );
  expect(
    queries.map((query) => [query.get("path"), query.get("after")]),
  ).toEqual([
    ["", null],
    ["/", `d:${name}`],
    ["/", "f:Readme"],
    ["/", `d:${name}`],
    ["/", null],
    ["/", null],
  ]);
  for (const query of queries) {
    expect(query.get("device_id")).toBe("device");
    expect(query.get("session_id")).toBe("session");
  }
});

test("directory paging reaches entries beyond the old 2000 entry cutoff exactly once", async () => {
  const names = Array.from({ length: 2001 }, (_, i) =>
    String(i).padStart(4, "0"),
  );
  const pages = [0, 1000, 2000].map((start) => {
    const entries = names.slice(start, start + 1000).map((name) => entry(name));
    return Response.json({
      ...root,
      entries,
      next_cursor: start < 2000 ? `f:${entries.at(-1)?.name}` : undefined,
    });
  });
  await withPages(pages, async () => {
    const seen: string[] = [];
    let target: DirectoryTarget | undefined = "/";
    while (target !== undefined) {
      const page: DirectoryPage = await readDirectoryPage("d", "s", target);
      for (const item of page.listing.entries) seen.push(item.name);
      target = page.next;
    }
    expect(seen).toEqual(names);
  });
});

test("empty final pages retain the way back and drive cursors are not paths", async () => {
  const drives = { normalized_path: "", parent_path: "" };
  const queries = await withPages(
    [
      Response.json({
        ...drives,
        entries: [entry("C:\\", true)],
        next_cursor: "d:C:\\",
      }),
      Response.json({ ...drives, entries: [] }),
      Response.json({ normalized_path: "C:\\", parent_path: "", entries: [] }),
    ],
    async () => {
      const drivesPage = await readDirectoryPage("d", "s", "");
      if (!drivesPage.next) throw new Error("Missing drive continuation");
      const empty = await readDirectoryPage("d", "s", drivesPage.next);
      expect(empty.listing.entries).toEqual([]);
      expect(empty.next).toBeUndefined();
      expect(empty.previous?.number).toBe(1);
      const child = await readDirectoryPage("d", "s", "C:\\");
      expect(child.previous).toBeUndefined();
      expect(child.number).toBe(1);
    },
  );
  expect(
    queries.map((query) => [query.get("path"), query.get("after")]),
  ).toEqual([
    ["", null],
    ["", "d:C:\\"],
    ["C:\\", null],
  ]);
});

test("directory pages reject malformed entries, ambiguous cursors and invalid order", async () => {
  const item = entry("a");
  const valid = { ...root, entries: [item] };
  for (const page of [
    [],
    { ...root, entries: {} },
    { ...valid, parent_path: null },
    { ...valid, normalized_path: "/\0" },
    { ...valid, truncated: true },
    ...[null, 1, "", "a", "d:a", "f:b", "f:A"].map((next_cursor) => ({
      ...valid,
      next_cursor,
    })),
    { ...root, entries: [], next_cursor: "f:a" },
    { ...root, entries: [item, item] },
    { ...root, entries: [item, entry("A")] },
    { ...root, entries: [item, entry("b", true)] },
    { ...root, entries: [{ ...item, size: -1 }] },
    { ...root, entries: [{ ...item, directory: 1 }] },
    { ...root, entries: [{ ...item, modified_unix_seconds: 1.2 }] },
    ...["", ".", "..", "a/b", "a\0b", "\ud800", "文".repeat(171)].map(
      (name) => ({
        ...root,
        entries: [entry(name)],
        next_cursor: `f:${name}`,
      }),
    ),
  ]) {
    await withPages([Response.json(page)], async () => {
      await expect(readDirectoryPage("d", "s", "/")).rejects.toThrow();
    });
  }
});

test("a failed or non-advancing continuation can be retried from the same page", async () => {
  const start = { ...root, entries: [entry("b")], next_cursor: "f:b" };
  const end = { ...root, entries: [entry("c")] };
  const queries = await withPages(
    [
      Response.json(start),
      Response.json({}, { status: 403 }),
      Response.json(start),
      Response.json({ ...root, entries: [entry("a"), entry("c")] }),
      Response.json({ ...end, normalized_path: "/elsewhere" }),
      Response.json(end),
    ],
    async () => {
      const initial = await readDirectoryPage("d", "s", "/");
      const next = initial.next;
      if (!next) throw new Error("Missing cursor");
      const resume = () => readDirectoryPage("d", "s", next);
      await expect(resume()).rejects.toBeInstanceOf(ApiError);
      await expect(resume()).rejects.toThrow("分页顺序");
      await expect(resume()).rejects.toThrow("分页顺序");
      await expect(resume()).rejects.toThrow("目录路径");
      const result = await resume();
      expect(result.listing.entries[0]?.name).toBe("c");
      expect(result.number).toBe(2);
    },
  );
  expect(queries.map((query) => query.get("after"))).toEqual([
    null,
    "f:b",
    "f:b",
    "f:b",
    "f:b",
    "f:b",
  ]);
});

test("a cancelled request cannot publish a late directory response after navigation", async () => {
  const late = Promise.withResolvers<Response>();
  const fetch = spyOn(globalThis, "fetch")
    .mockReturnValueOnce(late.promise)
    .mockResolvedValueOnce(Response.json({ ...root, entries: [entry("new")] }));
  try {
    const controller = new AbortController();
    const stale = readDirectoryPage("d", "s", "/old", controller.signal);
    controller.abort(new Error("cancelled"));
    const current = await readDirectoryPage("d", "s", "/");
    late.resolve(
      Response.json({ ...root, normalized_path: "/old", entries: [] }),
    );
    await expect(stale).rejects.toThrow("cancelled");
    expect(current.listing.entries[0]?.name).toBe("new");
  } finally {
    fetch.mockRestore();
  }
});

import { LoadingSkeleton } from "../../components/loading";
import { useConnectionRequests } from "../../store/connection_requests";
import { useEffect, useMemo, useRef, useState } from "react";
import { Button, Chip, toast } from "@heroui/react";
import { Empty } from "../../layout/page";
import { Dialog, Notice, failureText } from "../../components/form";
import { useApprovals, useDevices } from "../../store/devices";
import { useSessions } from "../../store/sessions";
import { cancelApproval } from "../../modules/identity/identity.service";
import type { Approval } from "../../modules/identity/identity.types";
const pageSize = 50;
const labels: Record<string, string> = {
  pending: "待验证",
  approved: "已验证",
  denied: "已拒绝",
  consumed: "已使用",
  cancelled: "已取消",
  failed: "发送失败",
  expired: "已过期",
};
export function RequestsPanel() {
  const { devices, loading, error: feedError } = useDevices();
  const approvals = useApprovals();
  const [visible, setVisible] = useState(pageSize);
  const history = useRef<HTMLDivElement>(null);
  const byId = useMemo(
    () => new Map(devices.map((item) => [item.id, item])),
    [devices],
  );
  const sessions = useSessions();
  const requests = useConnectionRequests();
  const [busy, setBusy] = useState("");
  const [error, setError] = useState("");
  const [now, setNow] = useState(Date.now());
  const [connecting, setConnecting] = useState<{
    approval: Approval;
    mode: "desktop" | "terminal";
  } | null>(null);
  useEffect(() => {
    let next = Infinity;
    const current = Date.now();
    for (const item of approvals) {
      const expiry = item.expiresAt * 1000;
      if (
        (item.state === "pending" || item.state === "approved") &&
        expiry > current
      )
        next = Math.min(next, expiry);
    }
    if (!Number.isFinite(next)) return;
    const timeout = setTimeout(
      () => setNow(Date.now()),
      Math.min(2147483647, Math.max(1, next - Date.now() + 50)),
    );
    return () => clearTimeout(timeout);
  }, [approvals, now]);
  async function act(
    item: Approval,
    cancel = false,
    mode: "desktop" | "terminal" = "desktop",
  ) {
    setBusy(item.id);
    setError("");
    try {
      if (cancel) {
        await cancelApproval(item.id);
        toast.success("申请已取消");
      } else {
        const device = byId.get(item.deviceId);
        if (!device) throw new Error("设备授权已撤销");
        await sessions.connect(
          { ...device, writeControl: item.writeControl },
          mode,
          { approvalId: item.id, preempt: true },
        );
        setConnecting(null);
        requests.setOpen(false);
      }
    } catch (error) {
      setError(failureText(error));
    } finally {
      setBusy("");
    }
  }
  return (
    <div className="space-y-3">
      <Notice>{error || feedError}</Notice>
      {loading ? (
        <LoadingSkeleton rows={3} />
      ) : approvals.length ? (
        <div
          ref={history}
          role="region"
          aria-label="连接申请记录"
          tabIndex={0}
          className="max-h-96 space-y-3 overflow-y-auto"
        >
          {approvals.slice(0, visible).map((item) => {
            const device = byId.get(item.deviceId);
            const state =
              (item.state === "pending" || item.state === "approved") &&
              item.expiresAt * 1000 <= now
                ? "expired"
                : item.state;
            return (
              <div
                key={item.id}
                className="border-border flex items-center justify-between gap-3 border-b pb-3"
              >
                <div className="min-w-0 space-y-1">
                  <p className="break-words text-sm font-medium">
                    {device?.name ?? "设备已不可访问"}
                  </p>
                  <Chip
                    variant="soft"
                    color={
                      state === "approved"
                        ? "success"
                        : state === "pending"
                          ? "warning"
                          : "default"
                    }
                  >
                    {labels[state] ?? "未知状态"}
                  </Chip>
                  <p className="text-muted text-xs">
                    有效期至{" "}
                    {new Date(item.expiresAt * 1000).toLocaleTimeString()}
                  </p>
                </div>
                {state === "approved" ? (
                  <div className="flex flex-wrap items-center gap-1.5">
                    {device?.captureAvailable && (
                      <Button
                        variant="secondary"
                        isDisabled={!device?.online || !!busy}
                        onPress={() =>
                          setConnecting({ approval: item, mode: "desktop" })
                        }
                      >
                        进入桌面
                      </Button>
                    )}
                    {device?.terminalAvailable && (
                      <Button
                        variant="secondary"
                        isDisabled={!device?.online || !!busy}
                        onPress={() =>
                          setConnecting({ approval: item, mode: "terminal" })
                        }
                      >
                        进入终端
                      </Button>
                    )}
                  </div>
                ) : state === "pending" ? (
                  <Button
                    variant="secondary"
                    isDisabled={!!busy}
                    onPress={() => void act(item, true)}
                  >
                    取消申请
                  </Button>
                ) : null}
              </div>
            );
          })}
          {visible < approvals.length && (
            <Button
              variant="tertiary"
              onPress={() => {
                history.current?.focus({ preventScroll: true });
                setVisible((count) => count + pageSize);
              }}
            >
              显示更早的申请
            </Button>
          )}
        </div>
      ) : (
        <Empty
          title="暂无连接申请"
          description="设备连接申请的验证状态会在这里更新。"
        />
      )}
      {connecting && (
        <Dialog
          title={
            connecting.mode === "terminal" ? "确认进入终端" : "确认进入桌面"
          }
          onClose={() => setConnecting(null)}
          busy={!!busy}
        >
          <div className="flex flex-col gap-3">
            <Notice>{error}</Notice>
            <p className="text-sm leading-7">
              {connecting.mode === "terminal"
                ? "此次连接将消耗一次性确认并开启交互式终端会话。"
                : "此次连接将使用一次性确认。如果设备已有活动桌面会话，继续连接将结束原有会话。"}
            </p>
            <div className="flex justify-end gap-2">
              <Button
                variant="tertiary"
                isDisabled={!!busy}
                onPress={() => setConnecting(null)}
              >
                取消
              </Button>
              <Button
                isPending={!!busy}
                onPress={() =>
                  void act(connecting.approval, false, connecting.mode)
                }
              >
                确认连接
              </Button>
            </div>
          </div>
        </Dialog>
      )}
    </div>
  );
}

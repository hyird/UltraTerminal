import { useEffect, useRef, useState, type ReactNode } from "react";
import { Button, Popover, toast } from "@heroui/react";
import { Dialog, FormActions, Notice, failureText } from "./form";
import { requestRestart } from "../modules/devices/device.service";
import type { DevicePlatform } from "../modules/devices/device.types";

export function SessionFilesButton({
  disabled,
  resetKey,
  children,
}: {
  disabled: boolean;
  resetKey: string;
  children: ReactNode;
}) {
  const [open, setOpen] = useState(false);

  useEffect(() => {
    setOpen(false);
  }, [resetKey]);

  useEffect(() => {
    if (disabled) setOpen(false);
  }, [disabled]);

  return (
    <Popover isOpen={open && !disabled} onOpenChange={setOpen}>
      <Button variant="tertiary" isDisabled={disabled}>
        文件
      </Button>
      <Popover.Content
        placement="bottom end"
        className="w-[min(44rem,calc(100vw-2rem))] max-w-none"
      >
        <Popover.Dialog className="p-3">
          {open && !disabled && children}
        </Popover.Dialog>
      </Popover.Content>
    </Popover>
  );
}

export function SessionRestartControl({
  deviceId,
  deviceName,
  platform,
  canRestart,
  disabled,
  resetKey,
  sessionLabel = "会话",
}: {
  deviceId: string;
  deviceName: string;
  platform: DevicePlatform;
  canRestart: boolean;
  disabled: boolean;
  resetKey: string;
  sessionLabel?: string;
}) {
  const [open, setOpen] = useState(false);
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState("");
  const idempotencyKey = useRef("");

  useEffect(() => {
    setOpen(false);
    setBusy(false);
    setError("");
    idempotencyKey.current = "";
  }, [resetKey, deviceId]);

  if (!canRestart) return null;

  async function submit(event: React.FormEvent) {
    event.preventDefault();
    if (busy) return;
    setBusy(true);
    setError("");
    try {
      if (!idempotencyKey.current) idempotencyKey.current = crypto.randomUUID();
      const result = await requestRestart(deviceId, idempotencyKey.current);
      if (result.status === "failed") throw new Error("设备未能执行重启");
      setOpen(false);
      toast.success("重启请求已提交，设备会短暂离线");
    } catch (err) {
      setError(failureText(err));
    } finally {
      setBusy(false);
    }
  }

  return (
    <>
      <Button
        variant="tertiary"
        isDisabled={disabled}
        onPress={() => {
          idempotencyKey.current = "";
          setError("");
          setOpen(true);
        }}
      >
        重启
      </Button>
      {open && (
        <Dialog
          title={`重启 ${deviceName}`}
          onClose={() => setOpen(false)}
          busy={busy}
        >
          <form className="flex flex-col gap-3" onSubmit={submit}>
            <Notice>{error}</Notice>
            <p className="text-sm leading-7">
              {platform === "linux-x64"
                ? `此操作将重启 Linux 主机并中断当前${sessionLabel}。请先保存远程设备上的工作。`
                : `此操作将重启 Windows 系统并中断当前${sessionLabel}。请先保存远程设备上的工作。`}
            </p>
            <FormActions
              onCancel={() => setOpen(false)}
              busy={busy}
              label="确认重启"
              danger
            />
          </form>
        </Dialog>
      )}
    </>
  );
}

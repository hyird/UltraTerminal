import { useEffect, useState } from "react";
import { Button, toast } from "@heroui/react";
import {
  Dialog,
  Field,
  FormActions,
  Notice,
  failureText,
} from "../../components/form";
import { requestApproval } from "../../modules/identity/identity.service";
import type { Device } from "../../modules/devices/device.types";

export function ApprovalDialog({
  device,
  onClose,
  onSent,
}: {
  device: Device | null;
  onClose: () => void;
  onSent: () => void;
}) {
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState("");

  useEffect(() => {
    setBusy(false);
    setError("");
  }, [device]);

  if (!device) return null;

  async function submit(event: React.FormEvent) {
    event.preventDefault();
    if (!device || busy) return;
    setBusy(true);
    setError("");
    try {
      await requestApproval(device.id, device.writeControl);
      onClose();
      toast.success("连接验证已发送到你绑定的 Telegram");
      onSent();
    } catch (err) {
      setError(failureText(err));
    } finally {
      setBusy(false);
    }
  }

  return (
    <Dialog title={`申请连接 · ${device.name}`} onClose={onClose} busy={busy}>
      <form className="flex flex-col gap-3" onSubmit={submit}>
        <Notice>{error}</Notice>
        <p className="text-sm leading-7">
          验证消息将发送到你在个人安全中绑定的
          Telegram。请确认这是本人发起的连接，完成后从右上角连接申请通知中进入会话。
        </p>
        <FormActions busy={busy} onCancel={onClose} label="发送验证" />
      </form>
    </Dialog>
  );
}

export function VerificationDialog({
  state,
  initialError,
  onClose,
  onSubmit,
}: {
  state: {
    device: Device;
    preempt: boolean;
    target: "desktop" | "terminal";
  } | null;
  initialError: string;
  onClose: () => void;
  onSubmit: (
    device: Device,
    preempt: boolean,
    code: string,
    target: "desktop" | "terminal",
  ) => Promise<void>;
}) {
  const [code, setCode] = useState("");
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState(initialError);

  useEffect(() => {
    setCode("");
    setBusy(false);
    setError(initialError);
  }, [state, initialError]);

  if (!state) return null;

  return (
    <Dialog title="连接验证" onClose={onClose} busy={busy}>
      <form
        className="flex flex-col gap-3"
        onSubmit={(event) => {
          event.preventDefault();
          if (busy) return;
          setBusy(true);
          setError("");
          void onSubmit(state.device, state.preempt, code, state.target)
            .catch((err) => setError(failureText(err)))
            .finally(() => setBusy(false));
        }}
      >
        <Notice>{error}</Notice>
        <p className="text-muted text-sm">
          输入您当前账号 Google 验证器中的动态码。
        </p>
        <Field
          label="动态验证码"
          value={code}
          onChange={setCode}
          required
          minLength={6}
          maxLength={6}
          pattern="[0-9]{6}"
          autoComplete="one-time-code"
          inputMode="numeric"
          name="verification_code"
        />
        <FormActions busy={busy} onCancel={onClose} label="验证并连接" />
      </form>
    </Dialog>
  );
}

export function TakeoverDialog({
  device,
  connecting,
  onClose,
  onTakeover,
}: {
  device: Device | null;
  connecting: boolean;
  onClose: () => void;
  onTakeover: (device: Device) => Promise<void>;
}) {
  const [error, setError] = useState("");

  useEffect(() => {
    setError("");
  }, [device]);

  if (!device) return null;

  return (
    <Dialog title="设备已有活动会话" onClose={onClose} busy={connecting}>
      <div className="flex flex-col gap-3">
        <Notice>{error}</Notice>
        <p className="text-sm leading-7">
          继续连接 {device.name} 将接管设备并结束原有会话。
        </p>
        <div className="flex justify-end gap-2">
          <Button variant="tertiary" onPress={onClose}>
            取消
          </Button>
          <Button
            isPending={connecting}
            onPress={() => {
              setError("");
              void onTakeover(device).catch((err) =>
                setError(failureText(err)),
              );
            }}
          >
            接管并连接
          </Button>
        </div>
      </div>
    </Dialog>
  );
}

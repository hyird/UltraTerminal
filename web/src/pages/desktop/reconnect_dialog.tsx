import { Dialog, Field, FormActions, Notice } from "../../components/form";

export function DesktopReconnectDialog({
  verification,
  status,
  error,
  code,
  busy,
  approvalId,
  onCodeChange,
  onSubmit,
  onCancel,
}: {
  verification: "totp" | "telegram";
  status: string;
  error: string;
  code: string;
  busy: boolean;
  approvalId: string;
  onCodeChange: (value: string) => void;
  onSubmit: (event: React.FormEvent) => void;
  onCancel: () => void;
}) {
  return (
    <Dialog
      title={verification === "totp" ? "动态码重连验证" : "Telegram 重连验证"}
      onClose={onCancel}
      busy={busy}
    >
      <form className="flex flex-col gap-3" onSubmit={onSubmit}>
        <Notice>{error}</Notice>
        <p className="text-sm">{status}</p>
        {verification === "totp" && (
          <Field
            label="动态验证码"
            value={code}
            onChange={onCodeChange}
            required
            minLength={6}
            maxLength={6}
            pattern="[0-9]{6}"
            autoComplete="one-time-code"
            inputMode="numeric"
            name="verification_code"
          />
        )}
        <FormActions
          busy={busy || !!approvalId}
          onCancel={onCancel}
          label={
            verification === "totp"
              ? "验证并连接"
              : approvalId
                ? "等待验证"
                : "发送验证"
          }
        />
      </form>
    </Dialog>
  );
}

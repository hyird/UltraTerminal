import { useEffect, useRef, useState } from "react";
import { Button, Card, toast } from "@heroui/react";
import { useNavigate } from "react-router";
import { Field, failureText } from "../../components/form";
import { ApiError } from "../../lib/http";
import { login } from "../../modules/identity/identity.service";
import { useAuth } from "../../store/auth";
export function LoginPage() {
  const auth = useAuth();
  const navigate = useNavigate();
  const [username, setUsername] = useState("");
  const [password, setPassword] = useState("");
  const [code, setCode] = useState("");
  const [step, setStep] = useState<"password" | "totp" | "recovery">(
    "password",
  );
  const [busy, setBusy] = useState(false);
  const errorToastId = useRef<string | null>(null);
  function clearErrorToast() {
    if (errorToastId.current !== null) {
      toast.close(errorToastId.current);
      errorToastId.current = null;
    }
  }
  useEffect(() => {
    document.title = `${step === "password" ? "登录" : "身份验证"} · Ultraterimal`;
  }, [step]);
  useEffect(() => clearErrorToast, []);
  async function submit(event: React.FormEvent) {
    event.preventDefault();
    if (busy) return;
    setBusy(true);
    clearErrorToast();
    try {
      const user = await login(
        username,
        password,
        step === "password" ? undefined : code,
      );
      setPassword("");
      setCode("");
      auth.accept(user);
      navigate("/overview", { replace: true });
    } catch (reason) {
      if (reason instanceof ApiError && reason.code === "factor_required") {
        setStep("totp");
        setCode("");
      } else {
        const message =
          reason instanceof ApiError && reason.status === 401
            ? "账号、密码或验证码不正确，请重新输入"
            : failureText(reason);
        clearErrorToast();
        let id: string | null = null;
        id = toast.danger(message, {
          onClose: () => {
            if (errorToastId.current === id) errorToastId.current = null;
          },
        });
        errorToastId.current = id;
      }
    } finally {
      setBusy(false);
    }
  }
  return (
    <main className="bg-surface-secondary flex min-h-dvh items-center justify-center px-6 py-12">
      <Card className="w-full max-w-[26rem]">
        <div className="mb-7">
          <h1 className="text-2xl font-semibold tracking-tight">
            {step === "password"
              ? "登录"
              : step === "totp"
                ? "验证您的身份"
                : "使用恢复码"}
          </h1>
          {step !== "password" && (
            <p className="text-muted mt-3 text-sm leading-6">
              {step === "totp"
                ? "输入 Google 验证器中的六位动态验证码。"
                : "输入绑定验证器时保存的一次性恢复码。"}
            </p>
          )}
        </div>
        <form
          aria-label="账号登录"
          className="flex flex-col gap-3"
          onSubmit={submit}
        >
          {step === "password" ? (
            <>
              <Field
                label="用户名"
                value={username}
                onChange={setUsername}
                required
                maxLength={64}
                autoComplete="username"
                name="username"
              />
              <Field
                label="密码"
                type="password"
                value={password}
                onChange={setPassword}
                required
                autoComplete="current-password"
                name="password"
              />
            </>
          ) : (
            <Field
              key={step}
              label={step === "totp" ? "动态验证码" : "恢复码"}
              value={code}
              onChange={setCode}
              required
              maxLength={step === "totp" ? 6 : 32}
              pattern={step === "totp" ? "[0-9]{6}" : "[0-9a-fA-F]{32}"}
              autoComplete="one-time-code"
              name="verification_code"
              inputMode={step === "totp" ? "numeric" : "text"}
              autoFocus
            />
          )}
          <Button type="submit" className="mt-2 w-full" isPending={busy}>
            {step === "password" ? "登录" : "验证并登录"}
          </Button>
          {step !== "password" && (
            <div className="flex flex-wrap justify-between gap-1">
              <Button
                variant="ghost"
                onPress={() => {
                  setCode("");
                  clearErrorToast();
                  setStep(step === "totp" ? "recovery" : "totp");
                }}
              >
                {step === "totp" ? "无法使用验证器" : "使用动态验证码"}
              </Button>
              <Button
                variant="ghost"
                onPress={() => {
                  setStep("password");
                  setPassword("");
                  setCode("");
                  clearErrorToast();
                }}
              >
                返回登录
              </Button>
            </div>
          )}
        </form>
      </Card>
    </main>
  );
}

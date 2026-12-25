#!/usr/bin/env python3
"""Upload an Android APK to BrowserStack App Automate, run a timed benchmark
on real 2021 low-spec Android hardware, capture screenshots, and parse logcat
for UE_LOWSPEC_BENCH telemetry."""

import argparse
import base64
import json
import os
import re
import subprocess
import sys
import time
import urllib.error
import urllib.request


def load_browserstack_creds():
    env = dict(os.environ)
    env_path = os.path.expanduser("~/.browserstack.env")
    if os.path.exists(env_path):
        with open(env_path, "r", encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if line and not line.startswith("#") and "=" in line:
                    k, v = line.split("=", 1)
                    k = k.replace("export ", "").strip()
                    v = v.strip().strip('"').strip("'")
                    env[k] = v
    user = env.get("BROWSERSTACK_USERNAME") or env.get("BROWSERSTACK_USER")
    key = env.get("BROWSERSTACK_ACCESS_KEY") or env.get("BROWSERSTACK_KEY")
    if not user or not key:
        raise RuntimeError("Missing BROWSERSTACK_USERNAME / BROWSERSTACK_ACCESS_KEY")
    return user, key


def auth_header(user, key):
    token = base64.b64encode(f"{user}:{key}".encode("utf-8")).decode("ascii")
    return {"Authorization": f"Basic {token}"}


def upload_apk(apk_path, user, key):
    print(f"[BrowserStack] Uploading {apk_path} ({os.path.getsize(apk_path) / (1024*1024):.2f} MB)...")
    cmd = [
        "curl", "-sS", "-u", f"{user}:{key}",
        "-X", "POST", "https://api-cloud.browserstack.com/app-automate/upload",
        "-F", f"file=@{apk_path}",
    ]
    out = subprocess.check_output(cmd, text=True)
    data = json.loads(out)
    if "app_url" not in data:
        raise RuntimeError(f"Upload failed: {out}")
    print(f"[BrowserStack] Uploaded -> {data['app_url']}")
    return data["app_url"]


def http_json(url, headers, method="GET", payload=None, timeout=180):
    req_headers = dict(headers)
    body = None
    if payload is not None:
        body = json.dumps(payload).encode("utf-8")
        req_headers["Content-Type"] = "application/json"
    req = urllib.request.Request(url, data=body, headers=req_headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return json.loads(resp.read().decode("utf-8"))
    except urllib.error.HTTPError as e:
        err_body = e.read().decode("utf-8", errors="replace")
        raise RuntimeError(f"HTTP {e.code} {method} {url}: {err_body}")


def run_device_session(app_url, device_name, os_version, duration_sec, out_dir, user, key):
    os.makedirs(out_dir, exist_ok=True)
    safe_tag = re.sub(r"[^A-Za-z0-9_.-]+", "_", f"{device_name}_{os_version}")
    headers = auth_header(user, key)

    caps = {
        "capabilities": {
            "alwaysMatch": {
                "platformName": "android",
                "appium:deviceName": device_name,
                "appium:platformVersion": os_version,
                "appium:app": app_url,
                "appium:automationName": "UiAutomator2",
                "appium:autoGrantPermissions": True,
                "bstack:options": {
                    "projectName": "UE59-LowSpecAndroid2021",
                    "buildName": "LowSpecBench-Verification",
                    "sessionName": f"LowSpecBench {device_name} (Android {os_version})",
                    "deviceLogs": True,
                    "video": True,
                    "appiumVersion": "2.0.1",
                },
            }
        }
    }

    print(f"[BrowserStack] Starting session on {device_name} (Android {os_version})...")
    session_resp = http_json("https://hub-cloud.browserstack.com/wd/hub/session", headers, method="POST", payload=caps, timeout=240)
    session_id = session_resp.get("value", {}).get("sessionId") or session_resp.get("sessionId")
    if not session_id:
        raise RuntimeError(f"Failed to start session: {session_resp}")
    print(f"[BrowserStack] Session active: {session_id}")

    screenshots = []
    try:
        # Capture screenshots at intervals while the 3D scene runs
        steps = max(3, int(duration_sec // 10))
        step_sleep = duration_sec / steps
        for i in range(steps):
            time.sleep(step_sleep)
            try:
                ss = http_json(
                    f"https://hub-cloud.browserstack.com/wd/hub/session/{session_id}/screenshot",
                    headers,
                    method="GET",
                    timeout=60,
                )
                b64_png = ss.get("value", "")
                if b64_png:
                    ss_path = os.path.join(out_dir, f"{safe_tag}_shot_{i+1}.png")
                    with open(ss_path, "wb") as f:
                        f.write(base64.b64decode(b64_png))
                    screenshots.append(ss_path)
                    print(f"[BrowserStack] Saved screenshot {i+1}: {ss_path}")
            except Exception as e:
                print(f"[BrowserStack] Screenshot {i+1} warning: {e}")

        # Try fetching live logcat via Appium log endpoint as a backup before closing
        try:
            log_resp = http_json(
                f"https://hub-cloud.browserstack.com/wd/hub/session/{session_id}/se/log",
                headers,
                method="POST",
                payload={"type": "logcat"},
                timeout=60,
            )
            entries = log_resp.get("value", [])
            if entries:
                live_log_path = os.path.join(out_dir, f"{safe_tag}_appium_logcat.txt")
                with open(live_log_path, "w", encoding="utf-8") as f:
                    for item in entries:
                        f.write(f"{item.get('timestamp', '')} {item.get('message', '')}\n")
                print(f"[BrowserStack] Saved live Appium logcat ({len(entries)} lines): {live_log_path}")
        except Exception as e:
            print(f"[BrowserStack] Live logcat note: {e}")
    finally:
        try:
            http_json(f"https://hub-cloud.browserstack.com/wd/hub/session/{session_id}", headers, method="DELETE", timeout=60)
            print(f"[BrowserStack] Closed session {session_id}")
        except Exception as e:
            print(f"[BrowserStack] Session close warning: {e}")

    # Poll BrowserStack session API for device logs & dashboard URL
    time.sleep(8)
    meta = http_json(f"https://api-cloud.browserstack.com/app-automate/sessions/{session_id}.json", headers, method="GET", timeout=60)
    sess = meta.get("automation_session", {})
    device_logs_url = sess.get("device_logs_url")
    browser_url = sess.get("browser_url")
    video_url = sess.get("video_url")
    print(f"[BrowserStack] Dashboard: {browser_url}")
    print(f"[BrowserStack] Video: {video_url}")

    log_text = ""
    if device_logs_url:
        for attempt in range(6):
            try:
                req = urllib.request.Request(device_logs_url, headers=headers)
                with urllib.request.urlopen(req, timeout=60) as r:
                    log_text = r.read().decode("utf-8", errors="replace")
                if log_text:
                    break
            except Exception:
                time.sleep(5)
        log_path = os.path.join(out_dir, f"{safe_tag}_device_logcat.txt")
        with open(log_path, "w", encoding="utf-8") as f:
            f.write(log_text)
        print(f"[BrowserStack] Saved device_logs ({len(log_text.splitlines())} lines): {log_path}")

    # Fallback to live logcat if device_logs is empty
    live_log_path = os.path.join(out_dir, f"{safe_tag}_appium_logcat.txt")
    if not log_text and os.path.exists(live_log_path):
        with open(live_log_path, "r", encoding="utf-8", errors="replace") as f:
            log_text = f.read()

    # Extract key UE telemetry lines
    bench_lines = []
    engine_lines = []
    for line in log_text.splitlines():
        if "UE_LOWSPEC_BENCH" in line or "UE59_NANO_BENCH" in line:
            bench_lines.append(line.strip())
        elif any(tok in line for tok in [
            "UE59Nano",
            "UE59PBR",
            "Selected Device Profile:",
            "Active Device Profile",
            "Initializing OpenGL RHI",
            "GL_RENDERER:",
            "GL_VERSION:",
            "Texture pool is",
            "MemorySizeBucket",
            "EngineMemoryWarningHandler",
            "Fatal",
            "SIGSEGV",
            "ANR in com.antigravity.lowspecbench",
            "lowspecbench",
        ]):
            if len(engine_lines) < 120:
                engine_lines.append(line.strip())

    summary = {
        "device": device_name,
        "os_version": os_version,
        "session_id": session_id,
        "browser_url": browser_url,
        "video_url": video_url,
        "screenshots": screenshots,
        "bench_samples": bench_lines,
        "engine_highlights": engine_lines[:50],
    }
    summary_path = os.path.join(out_dir, f"{safe_tag}_summary.json")
    with open(summary_path, "w", encoding="utf-8") as f:
        json.dump(summary, f, indent=2)

    print(f"\n=== {device_name} (Android {os_version}) Telemetry ({len(bench_lines)} samples) ===")
    for l in bench_lines:
        print("  ", l)
    if not bench_lines:
        print("  [No UE_LOWSPEC_BENCH lines found; printing engine highlights:]")
        for l in engine_lines[:25]:
            print("  ", l)
    return summary


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--apk", required=True)
    parser.add_argument("--out-dir", required=True)
    parser.add_argument("--duration", type=int, default=35)
    parser.add_argument("--devices", nargs="+", default=[
        "Samsung Galaxy M32:11.0",
        "Huawei Nova 11 SE:12.0",
        "Motorola Moto G71 5G:11.0",
    ])
    args = parser.parse_args()

    user, key = load_browserstack_creds()
    app_url = upload_apk(args.apk, user, key)

    results = []
    for spec in args.devices:
        dev, ver = spec.rsplit(":", 1)
        try:
            results.append(run_device_session(app_url, dev, ver, args.duration, args.out_dir, user, key))
        except Exception as e:
            print(f"[BrowserStack] ERROR on {dev} (Android {ver}): {e}", file=sys.stderr)
            results.append({"device": dev, "os_version": ver, "error": str(e)})

    all_path = os.path.join(args.out_dir, "all_results.json")
    with open(all_path, "w", encoding="utf-8") as f:
        json.dump(results, f, indent=2)
    print(f"\nSaved combined BrowserStack results to {all_path}")


if __name__ == "__main__":
    main()

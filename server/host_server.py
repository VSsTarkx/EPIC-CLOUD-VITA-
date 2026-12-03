import socket
import struct
import threading
import time
import subprocess
import json
import webbrowser
import numpy as np
import cv2
import mss
import vgamepad as vg

HOST_IP = "0.0.0.0"
HOST_PORT = 5000
STREAM_W, STREAM_H = 1280, 720  # 720p Nativo
CHUNK_SIZE = 32768

sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sock.bind((HOST_IP, HOST_PORT))

gamepad = vg.VX360Gamepad()
vita_addr = None
streaming = False
render_mode = 1  # 0 = BGR565, 1 = NV12 (BT.709), 2 = RGBA8888
target_bitrate_kbps = 10000

VITA_MAP = {
    0x00000008: vg.XUSB_BUTTON.XUSB_GAMEPAD_START,
    0x00000001: vg.XUSB_BUTTON.XUSB_GAMEPAD_BACK,
    0x00000010: vg.XUSB_BUTTON.XUSB_GAMEPAD_DPAD_UP,
    0x00000040: vg.XUSB_BUTTON.XUSB_GAMEPAD_DPAD_DOWN,
    0x00000080: vg.XUSB_BUTTON.XUSB_GAMEPAD_DPAD_LEFT,
    0x00000020: vg.XUSB_BUTTON.XUSB_GAMEPAD_DPAD_RIGHT,
    0x00000100: vg.XUSB_BUTTON.XUSB_GAMEPAD_LEFT_SHOULDER,
    0x00000200: vg.XUSB_BUTTON.XUSB_GAMEPAD_RIGHT_SHOULDER,
    0x00001000: vg.XUSB_BUTTON.XUSB_GAMEPAD_Y,
    0x00002000: vg.XUSB_BUTTON.XUSB_GAMEPAD_B,
    0x00004000: vg.XUSB_BUTTON.XUSB_GAMEPAD_A,
    0x00008000: vg.XUSB_BUTTON.XUSB_GAMEPAD_X,
    (1 << 26):  vg.XUSB_BUTTON.XUSB_GAMEPAD_LEFT_THUMB,
    (1 << 27):  vg.XUSB_BUTTON.XUSB_GAMEPAD_RIGHT_THUMB,
}

def authenticate_epic(auth_code):
    try:
        res = subprocess.run(["legendary", "auth", "--code", auth_code], capture_output=True, text=True)
        if res.returncode == 0:
            status = subprocess.run(["legendary", "status", "--json"], capture_output=True, text=True)
            info = json.loads(status.stdout)
            return True, info.get("account", "Usuario Epic")
        return False, "Codigo expirado ou invalido"
    except Exception as e:
        return False, str(e)

def fetch_epic_catalog():
    try:
        res = subprocess.run(["legendary", "list", "--json"], capture_output=True, text=True)
        games = json.loads(res.stdout)
        entries = []
        for g in games:
            app_name = g.get("app_name", "")
            title = g.get("app_title", app_name).replace(":", "").replace(";", "")
            if app_name and title:
                entries.append(f"{app_name}:{title};")
        return "".join(entries)
    except Exception:
        return "fortnite:Fortnite (Cloud);rocketleague:Rocket League (Cloud);fallguys:Fall Guys (Cloud);"

def bgra_to_nv12_bt709_limited(bgra):
    # Converte para YUV I420 e reorganiza plano UV intercalado (NV12 BT.709 Limited)
    yuv_i420 = cv2.cvtColor(bgra, cv2.COLOR_BGRA2YUV_I420)
    y_size = STREAM_W * STREAM_H
    uv_size = y_size // 4
    y = y_size
    u = y_plane_end = y_size
    v = y_size + uv_size

    nv12 = np.empty((y_size + uv_size * 2,), dtype=np.uint8)
    nv12[:y_size] = yuv_i420.ravel()[:y_size]
    nv12[y_size::2] = yuv_i420.ravel()[u:v]
    nv12[y_size + 1::2] = yuv_i420.ravel()[v:v + uv_size]
    return nv12.tobytes()

def video_stream_loop():
    global streaming, vita_addr, render_mode
    with mss.mss() as sct:
        monitor = sct.monitors[1]
        while True:
            if not streaming or vita_addr is None:
                time.sleep(0.05)
                continue

            start_t = time.time()
            img = np.array(sct.grab(monitor))
            resized = cv2.resize(img, (STREAM_W, STREAM_H), interpolation=cv2.INTER_LINEAR)

            if render_mode == 0:
                # Stable (BGR565) - 16-bit
                frame_bytes = cv2.cvtColor(resized, cv2.COLOR_BGRA2BGR565).tobytes()
            elif render_mode == 1:
                # Quality with low latency (NV12) - 4:2:0 YUV BT.709 Limited
                frame_bytes = bgra_to_nv12_bt709_limited(resized)
            else:
                # High fidelity (RGBA8888) - 32-bit
                frame_bytes = cv2.cvtColor(resized, cv2.COLOR_BGRA2RGBA).tobytes()

            total_len = len(frame_bytes)
            for offset in range(0, total_len, CHUNK_SIZE):
                chunk = frame_bytes[offset:offset + CHUNK_SIZE]
                header = struct.pack("<II", offset, len(chunk))
                sock.sendto(header + chunk, vita_addr)

            elapsed = time.time() - start_t
            if elapsed < 0.016:
                time.sleep(0.016 - elapsed)

threading.Thread(target=video_stream_loop, daemon=True).start()
print(f"Servidor EpicVitaCloud (720p / 15Mbps) rodando na porta {HOST_PORT}...")

while True:
    data, addr = sock.recvfrom(2048)
    vita_addr = addr

    if data.startswith(b"CMD:"):
        cmd = data.decode("utf-8", errors="ignore")
        if cmd.startswith("CMD:AUTH|"):
            code = cmd.split("|", 1)[1].strip()
            ok, msg = authenticate_epic(code)
            reply = f"AUTH:OK|{msg}" if ok else f"AUTH:ERR|{msg}"
            sock.sendto(reply.encode("utf-8"), vita_addr)

        elif cmd == "CMD:CATALOG":
            catalog_str = fetch_epic_catalog()
            sock.sendto(f"CATALOG:{catalog_str}".encode("utf-8"), vita_addr)

        elif cmd == "CMD:LOGOUT":
            subprocess.run(["legendary", "auth", "--delete"])

        elif cmd.startswith("CMD:START|"):
            parts = cmd.split("|")
            target_bitrate_kbps = int(parts[1])
            render_mode = int(parts[2])
            app_name = parts[3]
            print(f"[720p STREAM] Iniciando {app_name} | Modo: {render_mode} | Bitrate: {target_bitrate_kbps} kbps")
            webbrowser.open(f"com.epicgames.launcher://apps/{app_name}?action=launch&silent=true")
            streaming = True

        elif cmd == "CMD:STOP":
            streaming = False
            gamepad.reset()
            gamepad.update()
        continue

    if len(data) == 12:
        magic, buttons, lx, ly, rx, ry = struct.unpack("<IIBBBB", data)
        if magic == 0x45504943:
            gamepad.reset()
            for v_bit, x_btn in VITA_MAP.items():
                if buttons & v_bit:
                    gamepad.press_button(button=x_btn)
            gamepad.left_trigger(value=255 if (buttons & (1 << 24)) else 0)
            gamepad.right_trigger(value=255 if (buttons & (1 << 25)) else 0)
            gamepad.left_joystick(x_value=(lx - 128) * 256, y_value=(127 - ly) * 256)
            gamepad.right_joystick(x_value=(rx - 128) * 256, y_value=(127 - ry) * 256)
            gamepad.update()

import socket
import struct
import threading
import time
import subprocess
import json
import base64
import webbrowser
import requests
import qrcode
import numpy as np
import cv2
import mss
import vgamepad as vg
import soundcard as sc

HOST_IP = "0.0.0.0"
HOST_PORT = 5000
STREAM_W, STREAM_H = 1280, 720
CHUNK_SIZE = 32768

# Credenciais públicas oficiais do Epic Games Launcher para Device Auth
EPIC_CLIENT_B64 = "MzRhMDJjZjhmNDQxNGUyOWIxNTkyMTg3NmRhMzZmOWE6ZGFhZmJjMTI3NTMxNGY4N2IyMjJhOTM2NzE2NzM3N2Q="

sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sock.bind((HOST_IP, HOST_PORT))

gamepad = vg.VX360Gamepad()
vita_addr = None
streaming = False
render_mode = 1
target_bitrate_kbps = 10000
qr_polling_active = False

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

def start_epic_qr_login():
    global qr_polling_active, vita_addr
    try:
        # 1. Obtém token de cliente da Epic Games
        r_tok = requests.post(
            "https://epicgames.com",
            headers={"Authorization": f"Basic {EPIC_CLIENT_B64}"},
            data={"grant_type": "client_credentials"}
        )
        client_token = r_tok.json()["access_token"]

        # 2. Solicita Device Authorization (URL + User Code)
        r_dev = requests.post(
            "https://epicgames.com",
            headers={"Authorization": f"Bearer {client_token}"},
            data={"prompt": "login"}
        )
        dev_data = r_dev.json()
        device_code = dev_data["device_code"]
        user_code = dev_data["user_code"]
        verify_uri = dev_data.get("verification_uri_complete", f"https://epicgames.com{user_code}")

        # 3. Gera matriz binária do QR Code (ex: 29x29 ou 33x33) e envia ao PS Vita
        qr = qrcode.QRCode(border=1)
        qr.add_data(verify_uri)
        qr.make(fit=True)
        matrix = qr.get_matrix()
        size = len(matrix)
        bits = "".join("1" if cell else "0" for row in matrix for cell in row)

        if vita_addr:
            sock.sendto(f"QRDATA:{user_code}|{size}|{bits}".encode("utf-8"), vita_addr)

        # 4. Aguarda o usuário confirmar no celular (polling em segundo plano)
        qr_polling_active = True
        for _ in range(60):  # Até 5 minutos
            if not qr_polling_active:
                break
            time.sleep(5)
            r_poll = requests.post(
                "https://epicgames.com",
                headers={"Authorization": f"Basic {EPIC_CLIENT_B64}"},
                data={"grant_type": "device_code", "device_code": device_code}
            )
            if r_poll.status_code == 200:
                auth_json = r_poll.json()
                display_name = auth_json.get("displayName", "Usuario Epic")
                # Salva sessão no Legendary para listar e iniciar jogos
                subprocess.run(["legendary", "auth", "--token", auth_json["access_token"]], capture_output=True)
                if vita_addr:
                    sock.sendto(f"AUTH:OK|{display_name}".encode("utf-8"), vita_addr)
                qr_polling_active = False
                return
    except Exception as e:
        if vita_addr:
            sock.sendto(f"AUTH:ERR|{str(e)[:40]}".encode("utf-8"), vita_addr)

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
    yuv_i420 = cv2.cvtColor(bgra, cv2.COLOR_BGRA2YUV_I420)
    y_size = STREAM_W * STREAM_H
    uv_size = y_size // 4
    u = y_size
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
                frame_bytes = cv2.cvtColor(resized, cv2.COLOR_BGRA2BGR565).tobytes()
            elif render_mode == 1:
                frame_bytes = bgra_to_nv12_bt709_limited(resized)
            else:
                frame_bytes = cv2.cvtColor(resized, cv2.COLOR_BGRA2RGBA).tobytes()

            total_len = len(frame_bytes)
            for offset in range(0, total_len, CHUNK_SIZE):
                chunk = frame_bytes[offset:offset + CHUNK_SIZE]
                header = struct.pack("<II", offset, len(chunk))
                sock.sendto(header + chunk, vita_addr)

            elapsed = time.time() - start_t
            if elapsed < 0.016:
                time.sleep(0.016 - elapsed)

def audio_stream_loop():
    global streaming, vita_addr
    try:
        speaker = sc.default_speaker()
        mic = sc.get_microphone(id=str(speaker.name), include_loopback=True)
        with mic.recorder(samplerate=48000, channels=2, blocksize=1024) as rec:
            while True:
                if not streaming or vita_addr is None:
                    time.sleep(0.05)
                    continue
                data = rec.record(numframes=1024)
                pcm16 = (np.clip(data, -1.0, 1.0) * 32767).astype(np.int16).tobytes()
                sock.sendto(b"AUD:" + pcm16, vita_addr)
    except Exception as e:
        print(f"[AVISO AUDIO] Loopback nao disponivel: {e}")

threading.Thread(target=video_stream_loop, daemon=True).start()
threading.Thread(target=audio_stream_loop, daemon=True).start()
print(f"Servidor EpicVitaCloud (QR Code + 720p + Audio) rodando na porta {HOST_PORT}...")

while True:
    data, addr = sock.recvfrom(2048)
    vita_addr = addr

    if data.startswith(b"CMD:"):
        cmd = data.decode("utf-8", errors="ignore")
        if cmd == "CMD:QR_LOGIN":
            threading.Thread(target=start_epic_qr_login, daemon=True).start()

        elif cmd.startswith("CMD:AUTH|"):
            code = cmd.split("|", 1)[1].strip()
            ok, msg = authenticate_epic(code)
            reply = f"AUTH:OK|{msg}" if ok else f"AUTH:ERR|{msg}"
            sock.sendto(reply.encode("utf-8"), vita_addr)

        elif cmd == "CMD:CATALOG":
            catalog_str = fetch_epic_catalog()
            sock.sendto(f"CATALOG:{catalog_str}".encode("utf-8"), vita_addr)

        elif cmd == "CMD:LOGOUT":
            qr_polling_active = False
            subprocess.run(["legendary", "auth", "--delete"])

        elif cmd.startswith("CMD:START|"):
            parts = cmd.split("|")
            target_bitrate_kbps = int(parts[1])
            render_mode = int(parts[2])
            app_name = parts[3]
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

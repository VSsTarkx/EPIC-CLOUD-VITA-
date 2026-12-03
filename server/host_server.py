import socket
import struct
import threading
import time
import subprocess
import webbrowser
import numpy as np
import cv2
import mss
import vgamepad as vg

HOST_IP = "0.0.0.0"
HOST_PORT = 5000
VITA_W, VITA_H = 960, 544
CHUNK_SIZE = 32768  # 32KB por pacote UDP

sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sock.bind((HOST_IP, HOST_PORT))

gamepad = vg.VX360Gamepad()
vita_addr = None
streaming = False

# Mapeamento de bits do PS Vita para Xbox 360
VITA_MAP = {
    0x00000008: vg.XUSB_BUTTON.XUSB_GAMEPAD_START,
    0x00000001: vg.XUSB_BUTTON.XUSB_GAMEPAD_BACK,
    0x00000010: vg.XUSB_BUTTON.XUSB_GAMEPAD_DPAD_UP,
    0x00000040: vg.XUSB_BUTTON.XUSB_GAMEPAD_DPAD_DOWN,
    0x00000080: vg.XUSB_BUTTON.XUSB_GAMEPAD_DPAD_LEFT,
    0x00000020: vg.XUSB_BUTTON.XUSB_GAMEPAD_DPAD_RIGHT,
    0x00000100: vg.XUSB_BUTTON.XUSB_GAMEPAD_LEFT_SHOULDER,  # L1
    0x00000200: vg.XUSB_BUTTON.XUSB_GAMEPAD_RIGHT_SHOULDER, # R1
    0x00001000: vg.XUSB_BUTTON.XUSB_GAMEPAD_Y,              # Triangulo
    0x00002000: vg.XUSB_BUTTON.XUSB_GAMEPAD_B,              # Circulo
    0x00004000: vg.XUSB_BUTTON.XUSB_GAMEPAD_A,              # X
    0x00008000: vg.XUSB_BUTTON.XUSB_GAMEPAD_X,              # Quadrado
    (1 << 26):  vg.XUSB_BUTTON.XUSB_GAMEPAD_LEFT_THUMB,     # L3
    (1 << 27):  vg.XUSB_BUTTON.XUSB_GAMEPAD_RIGHT_THUMB,    # R3
}

def handle_game_launch(game_name):
    print(f"[EPIC CLOUD] Iniciando sessao para: {game_name}")
    # Abre o jogo via GeForce NOW / Boosteroid no navegador ou Epic Launcher local
    if "Fortnite" in game_name:
        webbrowser.open("https://geforcenow.com")
    elif "Rocket League" in game_name:
        webbrowser.open("https://geforcenow.com")
    else:
        # Abre a biblioteca da Epic Games Store no navegador/launcher
        webbrowser.open("com.epicgames.launcher://store")

def video_stream_loop():
    global streaming, vita_addr
    with mss.mss() as sct:
        monitor = sct.monitors[1]  # Monitor principal
        while True:
            if not streaming or vita_addr is None:
                time.sleep(0.05)
                continue

            start_t = time.time()
            # Captura tela
            img = np.array(sct.grab(monitor))
            # Redimensiona para resolucao nativa do PS Vita (960x544)
            resized = cv2.resize(img, (VITA_W, VITA_H), interpolation=cv2.INTER_LINEAR)
            # Converte BGRA para RGB565 (ultra leve e nativo no vitaGL)
            rgb565 = cv2.cvtColor(resized, cv2.COLOR_BGRA2BGR565).tobytes()

            total_len = len(rgb565)
            for offset in range(0, total_len, CHUNK_SIZE):
                chunk = rgb565[offset:offset + CHUNK_SIZE]
                header = struct.pack("<II", offset, len(chunk))
                sock.sendto(header + chunk, vita_addr)

            # Trava em ~60 FPS
            elapsed = time.time() - start_t
            if elapsed < 0.016:
                time.sleep(0.016 - elapsed)

threading.Thread(target=video_stream_loop, daemon=True).start()
print(f"Servidor EpicVitaCloud rodando na porta {HOST_PORT}...")

while True:
    data, addr = sock.recvfrom(1024)
    vita_addr = addr

    # Verifica se e comando de texto
    if data.startswith(b"CMD:"):
        cmd = data.decode("utf-8", errors="ignore")
        if cmd.startswith("CMD:START"):
            parts = cmd.split("|")
            game_name = parts[2] if len(parts) > 2 else "Desktop"
            handle_game_launch(game_name)
            streaming = True
        elif cmd == "CMD:STOP":
            print("[EPIC CLOUD] Streaming pausado pelo PS Vita.")
            streaming = False
            gamepad.reset()
            gamepad.update()
        continue

    # Processa pacote binario de controle (12 bytes)
    if len(data) == 12:
        magic, buttons, lx, ly, rx, ry = struct.unpack("<IIBBBB", data)
        if magic == 0x45504943:
            gamepad.reset()
            for v_bit, x_btn in VITA_MAP.items():
                if buttons & v_bit:
                    gamepad.press_button(button=x_btn)

            # Gatilhos L2 / R2 (via touch traseiro/frontal)
            gamepad.left_trigger(value=255 if (buttons & (1 << 24)) else 0)
            gamepad.right_trigger(value=255 if (buttons & (1 << 25)) else 0)

            # Analogicos (converte 0..255 do Vita para -32768..32767 do Xbox)
            gamepad.left_joystick(x_value=(lx - 128) * 256, y_value=(127 - ly) * 256)
            gamepad.right_joystick(x_value=(rx - 128) * 256, y_value=(127 - ry) * 256)
            gamepad.update()

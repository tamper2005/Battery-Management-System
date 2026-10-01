#!/usr/bin/env python3
"""Simple serial-to-WebSocket bridge for BMS GUI.

Reads lines from a serial port and broadcasts each line to connected WebSocket clients.
Default WebSocket URL for GUI: ws://127.0.0.1:8765
"""

from __future__ import annotations

import argparse
import asyncio
from typing import Optional, Set

import serial
import serial.tools.list_ports
import websockets
from websockets.server import WebSocketServerProtocol

TEENSY_VID = 0x16C0


def auto_detect_port() -> Optional[str]:
    for p in serial.tools.list_ports.comports():
        desc = (p.description or "").lower()
        if p.vid == TEENSY_VID or "teensy" in desc or "usb serial" in desc:
            return p.device
    return None


class Bridge:
    def __init__(self, serial_port: Optional[str], baud: int, host: str, ws_port: int) -> None:
        self.serial_port = serial_port
        self.baud = baud
        self.host = host
        self.ws_port = ws_port
        self.clients: Set[WebSocketServerProtocol] = set()
        self.ser: Optional[serial.Serial] = None

    def open_serial(self) -> None:
        port = self.serial_port or auto_detect_port()
        if not port:
            raise RuntimeError("No serial port found. Pass --serial-port COMx")

        self.serial_port = port
        self.ser = serial.Serial(port=port, baudrate=self.baud, timeout=0.2)
        print(f"[bridge] Serial opened: {port} @ {self.baud}")

    async def ws_handler(self, websocket: WebSocketServerProtocol) -> None:
        self.clients.add(websocket)
        await websocket.send("[bridge] connected")
        print(f"[bridge] Client connected ({len(self.clients)} total)")
        try:
            async for message in websocket:
                msg = str(message).strip()
                if not msg:
                    continue

                if self.ser is None or not self.ser.is_open:
                    await websocket.send("[bridge] serial-not-open")
                    continue

                try:
                    self.ser.write((msg + "\n").encode("utf-8"))
                    await websocket.send(f"[bridge] tx {msg}")
                except Exception as exc:
                    await websocket.send(f"[bridge] tx-error {exc}")
        finally:
            self.clients.discard(websocket)
            print(f"[bridge] Client disconnected ({len(self.clients)} total)")

    async def broadcast(self, line: str) -> None:
        if not self.clients:
            return

        dead: list[WebSocketServerProtocol] = []
        for client in self.clients:
            try:
                await client.send(line)
            except Exception:
                dead.append(client)

        for client in dead:
            self.clients.discard(client)

    async def serial_loop(self) -> None:
        while True:
            if self.ser is None or not self.ser.is_open:
                try:
                    self.open_serial()
                    await self.broadcast(f"[bridge] serial-open {self.serial_port} @ {self.baud}")
                except Exception as exc:
                    msg = f"[bridge] Serial open failed: {exc}"
                    print(msg)
                    await self.broadcast(msg)
                    await asyncio.sleep(1.0)
                    continue

            try:
                raw = self.ser.readline()
                if not raw:
                    await asyncio.sleep(0.01)
                    continue

                line = raw.decode("utf-8", errors="ignore").strip()
                if line:
                    await self.broadcast(line)

                # Keep the event loop responsive even under heavy serial traffic,
                # otherwise websocket handshakes can time out.
                await asyncio.sleep(0)
            except Exception as exc:
                msg = f"[bridge] Serial read error: {exc}"
                print(msg)
                await self.broadcast(msg)
                try:
                    if self.ser is not None:
                        self.ser.close()
                except Exception:
                    pass
                self.ser = None
                await asyncio.sleep(1.0)

    async def run(self) -> None:
        async with websockets.serve(self.ws_handler, self.host, self.ws_port):
            print(f"[bridge] WebSocket listening on ws://{self.host}:{self.ws_port}")
            await self.serial_loop()


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="BMS Serial WebSocket Bridge")
    parser.add_argument("--serial-port", default=None, help="Serial port (e.g. COM3). Auto-detect if omitted.")
    parser.add_argument("--baud", type=int, default=115200, help="Serial baud rate")
    parser.add_argument("--host", default="127.0.0.1", help="WebSocket bind host")
    parser.add_argument("--ws-port", type=int, default=8765, help="WebSocket port")
    return parser.parse_args()


def main() -> None:
    args = parse_args()
    bridge = Bridge(args.serial_port, args.baud, args.host, args.ws_port)
    try:
        asyncio.run(bridge.run())
    except KeyboardInterrupt:
        print("\n[bridge] Stopped")


if __name__ == "__main__":
    main()

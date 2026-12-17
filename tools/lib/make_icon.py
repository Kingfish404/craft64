#!/usr/bin/env python3
"""Generate 128x128 RGBA PNG desktop icons for CRaft64 showcase environments (stdlib only)."""

import argparse
import math
import os
import struct
import zlib

W = H = 128


def _write_png(path: str, raw: bytearray) -> None:
	def chunk(tag: bytes, data: bytes) -> bytes:
		return (
			struct.pack(">I", len(data))
			+ tag
			+ data
			+ struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
		)

	scan = b"".join(b"\x00" + bytes(raw[y * W * 4 : (y + 1) * W * 4]) for y in range(H))
	png = (
		b"\x89PNG\r\n\x1a\n"
		+ chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 6, 0, 0, 0))
		+ chunk(b"IDAT", zlib.compress(scan, 6))
		+ chunk(b"IEND", b"")
	)
	parent = os.path.dirname(path)
	if parent:
		os.makedirs(parent, exist_ok=True)
	with open(path, "wb") as f:
		f.write(png)


def _rounded_box(x: int, y: int) -> tuple[bool, bool]:
	dx, dy = abs(x - 63.5), abs(y - 63.5)
	corner = max(dx - 44.0, 0.0) ** 2 + max(dy - 44.0, 0.0) ** 2
	inside = corner <= 14.0**2 and dx <= 58.0 and dy <= 58.0
	border = corner >= 10.5**2 or dx >= 54.5 or dy >= 54.5
	return inside, border


def _pixel(preset: str, x: int, y: int) -> tuple[int, int, int, int]:
	dx, dy = x - 64.0, y - 64.0
	dist = math.hypot(dx, dy)
	inside, border = _rounded_box(x, y)
	r = g = b = a = 0

	if preset in ("linux-homebrew", "macos-homebrew"):
		bg = (24, 42, 36) if preset == "linux-homebrew" else (44, 34, 24)
		bd = (72, 206, 146) if preset == "linux-homebrew" else (245, 176, 48)
		mug = (62, 198, 138) if preset == "linux-homebrew" else (242, 168, 38)
		foam = (246, 250, 246) if preset == "linux-homebrew" else (250, 246, 236)
		if inside:
			r, g, b, a = (*(bd if border else bg), 255)
		if 38 <= x <= 82 and 46 <= y <= 96:
			r, g, b, a = (*mug, 255)
		if 82 <= x <= 98 and 54 <= y <= 84 and (x >= 92 or y <= 60 or y >= 78):
			r, g, b, a = (*mug, 255)
		if 34 <= x <= 86 and 32 <= y <= 48:
			r, g, b, a = (*foam, 255)
	elif preset == "macos-tetris":
		if inside:
			r, g, b, a = (*((76, 175, 250) if border else (22, 26, 40)), 255)
		for x0, y0, x1, y1, col in (
			(28, 36, 50, 58, (235, 78, 92)),
			(52, 36, 74, 58, (235, 78, 92)),
			(76, 36, 98, 58, (235, 78, 92)),
			(52, 60, 74, 82, (235, 78, 92)),
			(28, 84, 50, 102, (56, 206, 148)),
			(52, 84, 74, 102, (56, 206, 148)),
			(76, 84, 98, 102, (246, 198, 58)),
		):
			if x0 <= x <= x1 and y0 <= y <= y1:
				r, g, b, a = (*col, 255)
				if x in (x0, x1) or y in (y0, y1):
					r, g, b = max(r - 45, 0), max(g - 45, 0), max(b - 45, 0)
	elif preset in ("darwin-gfx", "android-gles3"):
		fill = (58, 92, 198) if preset == "darwin-gfx" else (46, 184, 114)
		core = (250, 195, 40) if preset == "darwin-gfx" else (245, 200, 66)
		ring = (24, 34, 72) if preset == "darwin-gfx" else (24, 52, 92)
		cut = 32 if preset == "darwin-gfx" else 30
		if dist < 54:
			r, g, b, a = (*(core if abs(dx) + abs(dy) < cut else fill), 255)
		elif dist < 60:
			r, g, b, a = (*ring, 255)
	elif preset == "android-gles3-bench":
		if dist < 56:
			r, g, b, a = 18, 34, 62, 255
			if abs(dx) + abs(dy) < 38:
				r, g, b = (46, 204, 132) if (dx < 0 and dy < 0) else ((64, 180, 232) if dy < 0 else (248, 196, 58))
		elif dist < 60:
			r, g, b, a = 70, 218, 150, 255
	elif preset == "android-llama":
		if dist < 56:
			r, g, b, a = 42, 30, 88, 255
			star = abs(dx) ** 0.5 + abs(dy) ** 0.5
			if star < 6.0:
				r, g, b = 110, 232, 255
			elif star < 6.9:
				r, g, b = 192, 132, 252
		elif dist < 60:
			r, g, b, a = 120, 210, 255, 255
	elif preset == "android-termux":
		if inside:
			r, g, b, a = (*((58, 198, 126) if border else (24, 29, 36)), 255)
		if 28 <= x <= 58:
			cy_top = 38 + (x - 28) * 0.85
			cy_bot = 90 - (x - 28) * 0.85
			if (y <= 66 and abs(y - cy_top) <= 5.5) or (y >= 62 and abs(y - cy_bot) <= 5.5):
				r, g, b, a = 232, 245, 238, 255
		if 66 <= x <= 100 and 79 <= y <= 89:
			r, g, b, a = 68, 224, 142, 255
	elif preset == "geekbench6":
		if dist < 56:
			r, g, b, a = 24, 38, 66, 255
			ang = math.atan2(-dy, dx)
			if 34.0 <= dist <= 46.0 and (-0.45 <= ang <= math.pi + 0.45):
				r, g, b = (246, 124, 52) if ang < 0.7 else (64, 178, 245)
			if dist < 38.0 and dx > -4 and dy < 4 and abs(dx + dy) / 1.414 < 3.5:
				r, g, b = 252, 232, 92
			if dist < 8.0:
				r, g, b = 240, 245, 252
		elif dist < 60:
			r, g, b, a = 64, 178, 245, 255
	elif preset == "rar":
		if inside:
			r, g, b, a = (*((230, 178, 52) if border else (28, 32, 44)), 255)
		if 28 <= x <= 100:
			if 28 <= y <= 48:
				r, g, b, a = 196, 46, 134, 255
			elif 52 <= y <= 72:
				r, g, b, a = 42, 118, 214, 255
			elif 76 <= y <= 96:
				r, g, b, a = 48, 172, 86, 255
		if 56 <= x <= 72 and 26 <= y <= 98:
			r, g, b, a = 242, 198, 64, 255
		if 59 <= x <= 69 and 54 <= y <= 70:
			r, g, b, a = 176, 126, 28, 255
	elif preset == "vector-pinball":
		if inside:
			r, g, b, a = (*((72, 224, 255) if border else (14, 18, 34)), 255)
		for bx, by, br, col in (
			(44.0, 44.0, 14.0, (255, 72, 138)),
			(84.0, 44.0, 14.0, (72, 238, 168)),
			(64.0, 74.0, 13.0, (255, 206, 62)),
			(64.0, 100.0, 8.0, (236, 242, 250)),
		):
			d2 = (x - bx) ** 2 + (y - by) ** 2
			if d2 <= br**2:
				r, g, b, a = (*col, 255)
				if br >= 12.0 and d2 <= (br - 4.0) ** 2:
					r, g, b = col[0] // 3, col[1] // 3, col[2] // 3
	return r, g, b, a


PRESETS = (
	"linux-homebrew",
	"macos-homebrew",
	"macos-tetris",
	"darwin-gfx",
	"android-gles3",
	"android-gles3-bench",
	"android-llama",
	"android-termux",
	"geekbench6",
	"rar",
	"vector-pinball",
)


def main() -> None:
	ap = argparse.ArgumentParser(description="Generate a 128x128 PNG icon.")
	ap.add_argument("--preset", required=True, choices=PRESETS)
	ap.add_argument("--out", required=True)
	args = ap.parse_args()
	raw = bytearray(W * H * 4)
	for y in range(H):
		for x in range(W):
			o = (y * W + x) * 4
			raw[o : o + 4] = bytes(_pixel(args.preset, x, y))
	_write_png(args.out, raw)


if __name__ == "__main__":
	main()

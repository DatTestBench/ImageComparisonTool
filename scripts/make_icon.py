"""Generates the app icon: a picture split down the middle by a comparison slider, muted on the left and vivid on the right.

Usage: python scripts/make_icon.py [OUTPUT_DIR]   (default: resources/icon)
Writes icon_<size>.png for several sizes and ImageComparisonTool.ico. Needs Pillow and NumPy.
"""

import sys
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw, ImageFilter

SIZE = 2048  # Supersampled working resolution.


def Background():
	t = np.linspace(0.0, 1.0, SIZE)[:, None, None]
	top = np.array([34, 38, 54], dtype=np.float32)
	bottom = np.array([12, 13, 20], dtype=np.float32)
	rgb = np.broadcast_to(top * (1 - t) + bottom * t, (SIZE, SIZE, 3)).astype(np.uint8)
	image = Image.fromarray(rgb, "RGB").convert("RGBA")
	mask = Image.new("L", (SIZE, SIZE), 0)
	ImageDraw.Draw(mask).rounded_rectangle((0, 0, SIZE - 1, SIZE - 1), radius=int(SIZE * 0.2), fill=255)
	image.putalpha(mask)
	return image


def Scene(box):
	"""A sunset over mountains, as linear-ish RGB floats in [0, 1+], filling box (left, top, right, bottom)."""
	left, top, right, bottom = box
	width, height = right - left, bottom - top
	py, px = np.mgrid[0:height, 0:width].astype(np.float32) + 0.5
	u, v = px / width, py / height

	# Sky: deep blue at the top through magenta to a warm horizon.
	stops = np.array([[0.10, 0.16, 0.45], [0.55, 0.22, 0.55], [1.00, 0.55, 0.25], [1.00, 0.82, 0.45]], dtype=np.float32)
	position = np.clip(v / 0.62, 0.0, 1.0) * (len(stops) - 1)
	index = np.minimum(position.astype(int), len(stops) - 2)
	fraction = (position - index)[..., None]
	rgb = stops[index] * (1 - fraction) + stops[index + 1] * fraction

	# The sun, with a bright core and a wide glow.
	distance = np.hypot(u - 0.74, (v - 0.46) * height / width)
	rgb += np.array([1.0, 0.85, 0.55]) * np.exp(-(distance / 0.16) ** 2)[..., None] * 0.9
	rgb = np.where((distance < 0.085)[..., None], np.array([1.6, 1.45, 1.1]), rgb)

	# Two mountain ranges in front of the sky.
	far = 0.58 + 0.08 * np.sin(u * 9.0 + 0.6) + 0.05 * np.sin(u * 23.0)
	near = 0.72 + 0.10 * np.abs(np.sin(u * 4.2 + 1.3)) - 0.04 * np.sin(u * 17.0)
	rgb = np.where((v > far)[..., None], np.array([0.22, 0.14, 0.32]) * (1.2 - v[..., None] * 0.5), rgb)
	rgb = np.where((v > near)[..., None], np.array([0.07, 0.06, 0.12]), rgb)
	return rgb


def Encode(rgb):
	rgb = np.clip(rgb, 0.0, 1.0)
	return (rgb ** (1 / 1.25) * 255 + 0.5).astype(np.uint8)


def Picture(box, radius, split):
	left, top, right, bottom = box
	rgb = Scene(box)
	# The left half is the "before": desaturated, dimmer and clipped flat at SDR white.
	gray = rgb @ np.array([0.2126, 0.7152, 0.0722])
	muted = np.clip((rgb * 0.45 + gray[..., None] * 0.55) * 0.78, 0.0, 0.8)
	columns = np.arange(right - left)[None, :, None] + left
	rgb = np.where(columns < split, muted, rgb)

	layer = Image.new("RGBA", (SIZE, SIZE), (0, 0, 0, 0))
	layer.paste(Image.fromarray(Encode(rgb), "RGB"), (left, top))
	mask = Image.new("L", (SIZE, SIZE), 0)
	ImageDraw.Draw(mask).rounded_rectangle(box, radius=radius, fill=255)
	layer.putalpha(mask)
	return layer


def Shadow(box, radius):
	layer = Image.new("RGBA", (SIZE, SIZE), (0, 0, 0, 0))
	offset = int(SIZE * 0.015)
	left, top, right, bottom = box
	ImageDraw.Draw(layer).rounded_rectangle((left, top + offset, right, bottom + offset), radius=radius, fill=(0, 0, 0, 190))
	return layer.filter(ImageFilter.GaussianBlur(SIZE * 0.02))


def Slider(split, top, bottom):
	layer = Image.new("RGBA", (SIZE, SIZE), (0, 0, 0, 0))
	draw = ImageDraw.Draw(layer)
	line = int(SIZE * 0.018)
	draw.rectangle((split - line // 2, top, split + line // 2, bottom), fill=(255, 255, 255, 255))

	# The handle: a white disc with arrows pointing both ways.
	center = (split, (top + bottom) // 2)
	r = int(SIZE * 0.115)
	glow = Image.new("RGBA", (SIZE, SIZE), (0, 0, 0, 0))
	ImageDraw.Draw(glow).ellipse((center[0] - r * 1.15, center[1] - r * 1.15, center[0] + r * 1.15, center[1] + r * 1.15), fill=(0, 0, 0, 170))
	glow = glow.filter(ImageFilter.GaussianBlur(SIZE * 0.015))
	layer = Image.alpha_composite(glow, layer)
	draw = ImageDraw.Draw(layer)
	draw.ellipse((center[0] - r, center[1] - r, center[0] + r, center[1] + r), fill=(255, 255, 255, 255))
	ink = (24, 26, 38, 255)
	a = r * 0.42
	h = r * 0.36
	gap = r * 0.16
	for direction in (-1, 1):
		tip = center[0] + direction * (gap + a)
		base = center[0] + direction * gap
		draw.polygon([(tip, center[1]), (base, center[1] - h), (base, center[1] + h)], fill=ink)
	return layer


def Main():
	outputDir = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parent.parent / "resources" / "icon"
	outputDir.mkdir(parents=True, exist_ok=True)

	icon = Background()
	margin = int(SIZE * 0.14)
	box = (margin, int(SIZE * 0.2), SIZE - margin, SIZE - int(SIZE * 0.2))
	radius = int(SIZE * 0.07)
	split = SIZE // 2
	icon.alpha_composite(Shadow(box, radius))
	icon.alpha_composite(Picture(box, radius, split))
	icon.alpha_composite(Slider(split, box[1] - int(SIZE * 0.06), box[3] + int(SIZE * 0.06)))
	# Keep everything inside the rounded background.
	alpha = np.minimum(np.asarray(icon.getchannel("A")), np.asarray(Background().getchannel("A")))
	icon.putalpha(Image.fromarray(alpha))

	sizes = [16, 24, 32, 48, 64, 128, 256, 512, 1024]
	for size in sizes:
		icon.resize((size, size), Image.LANCZOS).save(outputDir / f"icon_{size}.png")
	icon.resize((256, 256), Image.LANCZOS).save(outputDir / "ImageComparisonTool.ico", sizes=[(s, s) for s in sizes if s <= 256])
	print(f"Wrote icon to {outputDir}")


if __name__ == "__main__":
	Main()

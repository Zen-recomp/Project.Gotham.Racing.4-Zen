"""Draw the app icon: an abstract track curve in red on dark.  usage: python3 -I icon.py <icon.png>   (1024 x 1024)"""
import math
import struct
import sys
import zlib

SIZE = 1024
MARGIN, RADIUS = 100, 186  # the rounded square of macOS icons


def bezier(p, steps=60):
    for i in range(steps + 1):
        t = i / steps
        u = 1 - t
        w = (u * u * u, 3 * u * u * t, 3 * u * t * t, t * t * t)
        yield tuple(sum(a * q[k] for a, q in zip(w, p)) for k in (0, 1))


# One line through two bends, wide in front and narrow far away.
CURVE = [*bezier([(330, 990), (330, 640), (740, 680), (720, 480)]), *list(bezier([(720, 480), (704, 340), (450, 420), (470, 236)]))[1:]]


def distances():
    """For every pixel near the curve: distance to its middle divided by the half width there."""
    near = {}
    for i in range(len(CURVE) - 1):
        (ax, ay), (bx, by) = CURVE[i], CURVE[i + 1]
        dx, dy = bx - ax, by - ay
        length = dx * dx + dy * dy
        half = 120 - 104 * i / (len(CURVE) - 2)
        reach = half + 3
        for y in range(int(min(ay, by) - reach), int(max(ay, by) + reach) + 1):
            for x in range(int(min(ax, bx) - reach), int(max(ax, bx) + reach) + 1):
                t = max(0.0, min(1.0, ((x - ax) * dx + (y - ay) * dy) / length))
                d = math.hypot(x - ax - t * dx, y - ay - t * dy)
                key = y * SIZE + x
                old = near.get(key)
                if old is None or d - half < old[0] - old[1]:
                    near[key] = (d, half, i + t)
    return near


def mix(a, b, t):
    return tuple(p + (q - p) * t for p, q in zip(a, b))


def main(path):
    near = distances()
    rows = bytearray()
    inner = SIZE / 2 - MARGIN - RADIUS
    for y in range(SIZE):
        rows.append(0)
        back = mix((44, 46, 54), (14, 15, 19), y / SIZE)
        qy = max(abs(y + 0.5 - SIZE / 2) - inner, 0)
        for x in range(SIZE):
            qx = max(abs(x + 0.5 - SIZE / 2) - inner, 0)
            alpha = max(0.0, min(1.0, RADIUS - math.hypot(qx, qy) + 0.5)) if qx and qy else float(max(qx, qy) <= RADIUS)
            color = back
            hit = near.get(y * SIZE + x)
            if hit:
                d, half, along = hit
                red = mix((236, 44, 48), (150, 18, 34), along / len(CURVE))
                color = mix(back, red, max(0.0, min(1.0, half - d + 0.5)))
                if along % 12 < 6:  # the dashed middle line
                    color = mix(color, (255, 240, 236), max(0.0, min(1.0, half * 0.09 - d + 0.5)))
            rows += bytes((*(int(c + 0.5) for c in color), int(alpha * 255 + 0.5)))

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", SIZE, SIZE, 8, 6, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(bytes(rows), 9)) + chunk(b"IEND", b""))


main(sys.argv[1])

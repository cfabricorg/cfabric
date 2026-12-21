import math

# Compact sphere + checker floor raytracer in direct-IR Python
w = 60
h = 26
for py in range(h):
    dy0 = (h * 0.5 - py) / h * 1.4
    row = ""
    for px in range(w):
        dx0 = (px - w * 0.5) / w * 2.4
        dz0 = 1.0
        inv = 1.0 / math.sqrt(dx0 * dx0 + dy0 * dy0 + dz0 * dz0)
        dx = dx0 * inv
        dy = dy0 * inv
        dz = dz0 * inv
        oy = 0.5
        cy = oy - 0.4
        cz = -3.0
        b = cy * dy + cz * dz
        c = cy * cy + cz * cz - 1.0
        disc = b * b - c
        v = 0.05
        hit = 0
        if disc > 0.0:
            t = -b - math.sqrt(disc)
            if t > 0.01:
                nx = dx * t
                ny = cy + dy * t
                nz = cz + dz * t
                lit = nx * 0.577 + ny * 0.577 - nz * 0.577
                if lit < 0.0:
                    lit = 0.0
                v = lit
                hit = 1
        if hit == 0 and dy < -0.001:
            tf = (-0.6 - oy) / dy
            if tf > 0.01 and tf < 30.0:
                fx = dx * tf
                fz = dz * tf
                check = (math.floor(fx) + math.floor(fz)) % 2
                if check == 0:
                    v = 0.65
                else:
                    v = 0.25
        if v > 0.8:
            row = row + "@"
        elif v > 0.6:
            row = row + "#"
        elif v > 0.4:
            row = row + "+"
        elif v > 0.2:
            row = row + "."
        else:
            row = row + " "
    print(row)

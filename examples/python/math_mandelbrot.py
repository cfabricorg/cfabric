import math

w = 60
h = 24
max_iter = 32
for py in range(h):
    ci = (py - h / 2.0) * (2.6 / h)
    row = ""
    for px in range(w):
        cr = (px - w * 0.65) * (3.2 / w)
        zr = 0.0
        zi = 0.0
        it = 0
        while it < max_iter and zr * zr + zi * zi <= 4.0:
            nzr = zr * zr - zi * zi + cr
            zi = 2.0 * zr * zi + ci
            zr = nzr
            it += 1
        if it == max_iter:
            row = row + "#"
        elif it > 12:
            row = row + "+"
        elif it > 5:
            row = row + "."
        else:
            row = row + " "
    print(row)
print(math.sin(math.pi / 2.0))

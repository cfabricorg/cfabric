def run():
    w = 200
    h = 200
    max_iter = 64
    total = 0
    for py in range(h):
        ci = (py - h / 2.0) * (3.0 / h)
        for px in range(w):
            cr = (px - w * 0.7) * (3.0 / w)
            zr = 0.0
            zi = 0.0
            it = 0
            while it < max_iter and zr * zr + zi * zi <= 4.0:
                nzr = zr * zr - zi * zi + cr
                zi = 2.0 * zr * zi + ci
                zr = nzr
                it += 1
            total += it
    return total

if __name__ == "__main__":
    print(run())

# Compact World3-style coupled system-dynamics simulation (1900-2100)
# Euler integration of population, industrial capital, food, resources, pollution.
pop = 1.65e9
cap = 2.1e11
res = 1.0e12
pol = 2.5e7
food_base = 3.5e11
dt = 0.25
steps = 800

for s in range(steps + 1):
    yr = 1900.0 + s * dt
    if s % 80 == 0:
        print(int(yr), int(pop / 1.0e6), int(cap / 1.0e9), int(res / 1.0e9), int(pol / 1.0e6))
    rf = res / 1.0e12
    if rf < 0.0:
        rf = 0.0
    if rf > 1.0:
        rf = 1.0
    pol_ratio = pol / 1.0e8
    io = cap * 0.32 * (0.2 + 0.8 * rf)
    food = food_base * (0.5 + 0.5 * (cap / 2.1e11)) / (1.0 + 0.08 * pol_ratio)
    fpc = food / pop
    bm = 1.0 - 0.15 * (io / pop / 100.0)
    if bm < 0.35:
        bm = 0.35
    if bm > 1.1:
        bm = 1.1
    dm = 1.0 / (0.4 + 0.6 * (fpc / 220.0)) + 0.04 * pol_ratio
    if dm < 0.5:
        dm = 0.5
    if dm > 4.0:
        dm = 4.0
    birth = pop * 0.042 * bm
    death = pop * 0.028 * dm
    cap_g = io * 0.18 - cap * 0.07
    res_u = io * 0.0032
    pol_g = io * 0.00018 - pol * 0.035

    pop = pop + (birth - death) * dt
    if pop < 1.0e6:
        pop = 1.0e6
    cap = cap + cap_g * dt
    if cap < 1.0e9:
        cap = 1.0e9
    res = res - res_u * dt
    if res < 0.0:
        res = 0.0
    pol = pol + pol_g * dt
    if pol < 1.0e6:
        pol = 1.0e6

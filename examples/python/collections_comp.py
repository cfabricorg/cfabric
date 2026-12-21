xs = [x * x for x in range(10) if x % 2 == 0]
print(len(xs))
for v in xs:
    print(v)

d = {"alpha": 1, "beta": 2}
d["gamma"] = 3
print(d["beta"])
print("alpha" in d)
print(d.get("missing", 42))

s = {10, 20, 20, 30}
print(len(s))
print(20 in s)

a, b = 100, 200
a, b = b, a
print(a, b)

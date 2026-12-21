def make_counter(start):
    n = start
    def inc(step=1):
        nonlocal n
        n += step
        return n
    return inc

class Base:
    def __init__(self, x):
        self.x = x
    def value(self):
        return self.x

class Doubled(Base):
    def value(self):
        return super().value() * 2

class Box:
    def __init__(self, v):
        self.v = v
    def __add__(self, other):
        return self.v + other.v
    def __len__(self):
        return self.v

c = make_counter(10)
print(c(1))
print(c(5))
f = lambda x: x * x + 1
print(f(6))
d = Doubled(21)
print(d.value())
print(isinstance(d, Base))
a = Box(10)
b = Box(32)
print(a + b)
print(len(b))

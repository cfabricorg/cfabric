def add(a: int, b: int) -> int:
    return a + b

def square(x: int) -> int:
    return x * x

def test_add():
    assert add(2, 3) == 5

def test_square():
    assert square(6) == 36

# Iterative in-place quicksort over a list (port of examples/c/sort_quick.c)
xs = [42, 7, 19, 3, 88, 12, 55, 1, 29, 64, 15, 8]
stack = [0, len(xs) - 1]
while len(stack) > 0:
    hi = stack.pop()
    lo = stack.pop()
    if lo < hi:
        pivot = xs[hi]
        i = lo
        for j in range(lo, hi):
            if xs[j] < pivot:
                tmp = xs[i]
                xs[i] = xs[j]
                xs[j] = tmp
                i += 1
        tmp = xs[i]
        xs[i] = xs[hi]
        xs[hi] = tmp
        stack.append(lo)
        stack.append(i - 1)
        stack.append(i + 1)
        stack.append(hi)

for v in xs:
    print(v)

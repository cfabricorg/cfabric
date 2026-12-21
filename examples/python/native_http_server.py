import cf_http


def health(param):
    return '{"status":"ok","engine":"cfabric-native-http"}'


def is_prime(n):
    if n < 2:
        return 0
    if n == 2:
        return 1
    if n % 2 == 0:
        return 0
    d = 3
    while d * d <= n:
        if n % d == 0:
            return 0
        d += 2
    return 1


def collatz_len(n):
    steps = 0
    while n > 1:
        if n % 2 == 0:
            n = n // 2
        else:
            n = 3 * n + 1
        steps += 1
    return steps


def collatz_max(limit):
    best = 0
    i = 1
    while i <= limit:
        c = collatz_len(i)
        if c > best:
            best = c
        i += 1
    return best


def prime_count(limit):
    count = 0
    n = 2
    while n <= limit:
        count += is_prime(n)
        n += 1
    return count


def handle_prime(param):
    n = int(param)
    if is_prime(n):
        return '{"n":' + str(n) + ',"is_prime":true,"engine":"cfabric-native-http"}'
    return '{"n":' + str(n) + ',"is_prime":false,"engine":"cfabric-native-http"}'


def handle_collatz(param):
    n = int(param)
    steps = collatz_len(n)
    return '{"n":' + str(n) + ',"steps":' + str(steps) + ',"engine":"cfabric-native-http"}'


def handle_collatz_max(param):
    lim = int(param)
    best = collatz_max(lim)
    return '{"limit":' + str(lim) + ',"best":' + str(best) + '}'


def handle_prime_count(param):
    lim = int(param)
    cnt = prime_count(lim)
    return '{"limit":' + str(lim) + ',"count":' + str(cnt) + '}'


def handle_echo(body):
    return '{"echo":' + body + '}'


app = cf_http.app()
cf_http.route(app, "GET", "/health", health)
cf_http.route(app, "POST", "/echo", handle_echo)
cf_http.route(app, "GET", "/compute/prime/{n}", handle_prime)
cf_http.route(app, "GET", "/compute/collatz/{n}", handle_collatz)
cf_http.route(app, "GET", "/compute/collatz_max/{limit}", handle_collatz_max)
cf_http.route(app, "GET", "/compute/prime_count/{limit}", handle_prime_count)

# Default port 18003, infinite keep-alive loop (0 = unlimited)
cf_http.serve(app, 18003, 0)

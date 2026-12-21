"""Minimal unmodified PyPI Django app running under CFabric --py-hybrid (METH_FASTCALL).

Setup:
    python3 -m venv examples/cfpkg-django-hybrid/.venv
    examples/cfpkg-django-hybrid/.venv/bin/pip install -r examples/cfpkg-django-hybrid/requirements.txt

Run:
    ./cfabric --py-hybrid \\
      --py-site-packages examples/cfpkg-django-hybrid/.venv/lib/python3.15/site-packages \\
      --py-jit-all --py-jit-stats \\
      examples/cfpkg-django-hybrid/src/app.py
"""
import sys
import time
import types
import django
from django.conf import settings
from django.http import JsonResponse
from django.test import Client
from django.urls import path

if not settings.configured:
    settings.configure(
        DEBUG=False,
        SECRET_KEY="cfabric-django-hybrid-demo",
        ROOT_URLCONF="cfabric_django_urls",
        ALLOWED_HOSTS=["*"],
        MIDDLEWARE=[],
    )
    django.setup()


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
        n = i
        steps = 0
        while n > 1:
            if n % 2 == 0:
                n = n // 2
            else:
                n = 3 * n + 1
            steps += 1
        if steps > best:
            best = steps
        i += 1
    return best


def prime_count(limit):
    count = 0
    n = 2
    while n <= limit:
        ok = 1
        if n > 2:
            if n % 2 == 0:
                ok = 0
            else:
                d = 3
                while d * d <= n:
                    if n % d == 0:
                        ok = 0
                        break
                    d += 2
        count += ok
        n += 1
    return count


def v_health(request):
    return JsonResponse({"status": "ok", "django": django.get_version()})


def v_prime(request, n):
    return JsonResponse({"n": n, "is_prime": bool(is_prime(n))})


def v_collatz(request, n):
    return JsonResponse({"n": n, "steps": collatz_len(n)})


def v_collatz_max(request, limit):
    return JsonResponse({"limit": limit, "best": collatz_max(limit)})


def v_prime_count(request, limit):
    return JsonResponse({"limit": limit, "count": prime_count(limit)})


urlpatterns = [
    path("health", v_health),
    path("compute/prime/<int:n>", v_prime),
    path("compute/collatz/<int:n>", v_collatz),
    path("compute/collatz_max/<int:limit>", v_collatz_max),
    path("compute/prime_count/<int:limit>", v_prime_count),
]


def cfabric_run():
    url_mod = types.ModuleType("cfabric_django_urls")
    url_mod.urlpatterns = urlpatterns
    sys.modules["cfabric_django_urls"] = url_mod
    settings.ROOT_URLCONF = "cfabric_django_urls"

    client = Client()
    assert client.get("/health").status_code == 200
    assert client.get("/compute/prime/999983").json()["is_prime"] is True
    assert client.get("/compute/collatz/837799").json()["steps"] == 524
    assert client.get("/compute/collatz_max/2000").json()["best"] == 181
    assert client.get("/compute/prime_count/10000").json()["count"] == 1229
    assert client.get("/missing").status_code == 404

    cfn = sys.modules.get("_cfabric_native")
    nat = {
        fn.__name__: (cfn.is_native(fn) if cfn is not None else False)
        for fn in (is_prime, collatz_len, collatz_max, prime_count)
    }
    print(f"PASS Django {django.get_version()}: health=ok prime=True collatz=524 cm=181 pc=1229 404=ok native={nat}")

    for url, n in [
        ("/health", 300),
        ("/compute/prime/999983", 300),
        ("/compute/collatz/837799", 300),
        ("/compute/collatz_max/2000", 40),
        ("/compute/prime_count/10000", 40),
    ]:
        client.get(url)
        t0 = time.perf_counter()
        for _ in range(n):
            assert client.get(url).status_code == 200
        dt = time.perf_counter() - t0
        print(f"  {url:28s} {n/dt:8.0f} RPS  ({dt*1000/n:6.3f} ms/req)")


if __name__ == "__main__":
    cfabric_run()

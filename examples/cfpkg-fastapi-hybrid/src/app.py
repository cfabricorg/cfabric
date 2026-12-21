import sys
import time
from fastapi import FastAPI
from pydantic import BaseModel

app = FastAPI(title="CFabric Auto-JIT + FastAPI")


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


class PrimeResult(BaseModel):
    n: int
    is_prime: bool
    engine: str = "cfabric-arm64"


@app.get("/health")
async def health():
    return {"status": "ok", "engine": "cfabric+fastapi"}


@app.get("/compute/prime/{n}", response_model=PrimeResult)
async def check_prime(n: int):
    return PrimeResult(n=n, is_prime=bool(is_prime(n)))


@app.get("/compute/collatz/{n}")
async def collatz(n: int):
    return {"n": n, "steps": collatz_len(n), "engine": "cfabric-arm64"}


def cfabric_run():
    if "--serve" in sys.argv:
        import uvicorn
        idx = sys.argv.index("--serve")
        port = int(sys.argv[idx + 1]) if idx + 1 < len(sys.argv) else 8080
        uvicorn.run(app, host="127.0.0.1", port=port)
        return

    from fastapi.testclient import TestClient
    client = TestClient(app)

    r1 = client.get("/health")
    assert r1.status_code == 200 and r1.json()["status"] == "ok", r1.text

    r2 = client.get("/compute/prime/999983")
    assert r2.status_code == 200 and r2.json()["is_prime"] is True, r2.text

    r3 = client.get("/compute/prime/100")
    assert r3.status_code == 200 and r3.json()["is_prime"] is False, r3.text

    r4 = client.get("/compute/collatz/837799")
    assert r4.status_code == 200 and r4.json()["steps"] == 524, r4.text

    r5 = client.get("/compute/prime/notanint")
    assert r5.status_code == 422, r5.text

    spec = client.get("/openapi.json")
    assert spec.status_code == 200 and "/compute/collatz/{n}" in spec.json()["paths"]

    # Show native speed on the auto-JIT'd function inside FastAPI!
    t0 = time.perf_counter()
    best = 0
    for i in range(1, 20001):
        c = collatz_len(i)
        if c > best:
            best = c
    dt_ms = (time.perf_counter() - t0) * 1000.0
    native_flag = getattr(collatz_len, "__cfabric_native__", False)
    print(f"PASS FastAPI hybrid: health=ok prime(999983)=True collatz(837799)=524 422=ok openapi=ok")
    print(f"collatz_len(1..20000) best={best} native={native_flag} time={dt_ms:.2f}ms")


if __name__ == "__main__":
    cfabric_run()

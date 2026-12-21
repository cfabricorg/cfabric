import re
import json
import hashlib
import os

def check_pos(x):
    if x < 0:
        raise ValueError("must be non-negative")
    return x

try:
    print(check_pos(5))
    print(check_pos(-1))
except ValueError:
    print("caught ValueError")
finally:
    print("finally ok")

print(re.search("\\d+", "cfabric 2026"))
doc = "{\"lang\": \"python\", \"direct_ir\": 1}"
print(json.get_str(doc, "lang"))
print(json.get_i64(doc, "direct_ir"))
print(hashlib.sha256_hex("cfabric"))

with open("/tmp/cfpy_ex.txt", "w") as f:
    f.write("direct-ir io")
with open("/tmp/cfpy_ex.txt", "r") as g:
    print(g.read())
os.remove("/tmp/cfpy_ex.txt")

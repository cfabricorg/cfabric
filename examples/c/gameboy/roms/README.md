# Game Boy ROMs used by the tests

All ROMs are from blargg's Game Boy hardware test suites, mirrored unmodified
at <https://github.com/retrio/gb-test-roms> (original home:
<http://blargg.8bitalley.com/parodius/gb-tests/>). Author: Shay Green
(blargg). The suites are freely redistributable per their own documentation
(readme.txt); they are test utilities, not games, and are kept here only as
regression inputs for `tests/integration/gameboy/test_gameboy.py`. Fetched 2026-11-29. SHA-256 for every file is listed below.

```
fe61349cbaee10cc384b50f356e541c90d1bc380185716706b5d8c465a03cf89  cpu_instrs_01_special.gb
fb90b0d2b9501910c49709abda1d8e70f757dc12020ebf8409a7779bbfd12229  cpu_instrs_02_interrupts.gb
ca553e606d9b9c86fbd318f1b916c6f0b9df0cf1774825d4361a3fdff2e5a136  cpu_instrs_03_op_sp_hl.gb
7686aa7a39ef3d2520ec1037371b5f94dc283fbbfd0f5051d1f64d987bdd6671  cpu_instrs_04_op_r_imm.gb
d504adfa0a4c4793436a154f14492f044d38b3c6db9efc44138f3c9ad138b775  cpu_instrs_05_op_rp.gb
17ada54b0b9c1a33cd5429fce5b765e42392189ca36da96312222ffe309e7ed1  cpu_instrs_06_ld_r_r.gb
ab31d3daaaa3a98bdbd9395b64f48c1bdaa889aba5b19dd5aaff4ec2a7d228a3  cpu_instrs_07_jumps.gb
974a71fe4c67f70f5cc6e98d4dc8c096057ff8a028b7bfa9f7a4330038cf8b7e  cpu_instrs_08_misc.gb
b28e1be5cd95f22bd1ecacdd33c6f03e607d68870e31a47b15a0229033d5ba2a  cpu_instrs_09_op_r_r.gb
7f5b8e488c6988b5aaba8c2a74529b7c180c55a58449d5ee89d606a07c53514a  cpu_instrs_10_bit_ops.gb
0ec0cf9fda3f00becaefa476df6fb526c434abd9d4a4beac237c2c2692dac5d3  cpu_instrs_11_op_a_hl.gb
8c5e12f41e0ba5bbca796944f92ffe6de28809198682c4332e38d1b3cf56fcf2  cpu_instrs.gb
646067b3d6c79fda810e9c3f1cb7c0efd5abb0a7ac06437c54e65720c15d9925  instr_timing.gb
791cb418fd054b482a6ada5017e2405b96c2373a0f3914c6b23afeee76fa98ce  mem_timing.gb
```

## Libbet and the Magic Floor (phase-2 golden-frames ROM)

`libbet.gb` v0.08 — (c) 2024 Damian Yerrick, **zlib license** (LICENSE.txt in
this directory), source: <https://github.com/pinobatch/libbet>. An actual
homebrew game (used for the interactive demo and golden-frame hashes), not a
test suite.

```
3607412031c8287cf878299ce96e581e85b852dde703806343b95576fa3ff1a9  libbet.gb
7bd353e765c8d32a7a048929d008e9bb17fa28d7ee4b619f80b67538e9bb82ff  LICENSE.txt
```

`GB_ROM=/path/to/rom.gb make demo-gameboy` runs any DMG ROM you provide.

## blargg's DMG sound hardware tests (`dmg_sound/`)

Also by Shay Green (blargg), from the same mirror
(`dmg_sound/rom_singles/`, fetched 2026-11-29). These report through cart RAM
at `$A000` (`0x80` while running, the result code otherwise, with the test
name at `$A004`); `gb_cli --cartram` decodes that. Six pass; the other six are
pinned known deviations in `tests/integration/gameboy/test_gameboy.py` (wave-RAM access while
channel 3 is playing, and two sweep edges).

```
c6b9fa4b9d9d26919b33ebe78a6ef19ad2df854186cf741ca2746179cc9fc3f1  01-registers.gb
745544125a5065729cab22494a79f65c3836e4426f89e4cc43d330afe711b413  02-len ctr.gb
bb11e7266a7143bafb8aa2a73ca70957c6011f36cd4e0b6aaf0678378294e75c  03-trigger.gb
58bc14541d91bb020c7761b423825b3432cfde7ee2fa4d1116126e4cb9573c7e  04-sweep.gb
f582ca3a0b2544b9510797d7d4dd56a17f53e000511b0ae88a6353200dcd9167  05-sweep details.gb
1a511e95e84ed6fe6077cabf451a98b4e01fdef59cadae3efbc178113eb064b1  06-overflow on trigger.gb
56bf5b0c18b996929c9b052ba5a02b450cb619bb6c24cc1d34ea20951c977bf7  07-len sweep period sync.gb
31cb41f7be106a708ec0bc94f2a9d0b506d247cd591e9d0a2a6a960dc3bf6595  08-len ctr during power.gb
378b86f6a25daa16855260d7ef0c24e48146ba05df434a0b5413983a1447e875  09-wave read while on.gb
fa63c8ed7473411e54285d318e33bf23ff6d637ed2caa7555ddeaf80578e3279  10-wave trigger while on.gb
d27dab46e8b881028723f1975328572d38e25d295289b974cd698916a0be5dab  11-regs after power.gb
2efbecd2c6d40928d44f45da4f634626bcd2790165b3949aedfe377c73913774  12-wave write while on.gb
731ee0cf7dc72634630f4d14b3bed84223dee2eac6f019e511c631b3526dc7b6  readme.txt
```

## dmg-acid2 (PPU conformance)

Matt Currie's definitive DMG PPU test, **MIT license** (`dmg-acid2-LICENSE.txt`).
ROM from the v1.0 GitHub release
(<https://github.com/mattcurrie/dmg-acid2/releases/tag/v1.0>); reference image
from the repository (`img/reference-dmg.png`, a 160x144 2-bit greyscale PNG).
`tests/integration/gameboy/test_gameboy.py` decodes the PNG and requires the rendered shade
framebuffer to match it byte-for-byte through both compilers.

```
464e14b7d42e7feea0b7ede42be7071dc88913f75b9ffa444299424b63d1dff1  dmg-acid2.gb
ca966d50895c7efef05838590d148c2cbfd7fba57dab986f25b35b4da71abb57  dmg-acid2-reference.png
2b5ed6f8abbded3913a08ebe8f4eedb340735efc3b024570244d6efa73418044  dmg-acid2-LICENSE.txt
```

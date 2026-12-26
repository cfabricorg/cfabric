// 320x200 Reflective 3D Raytracer (IEEE-754 f64) — Rust port of
// examples/c/raytracer.c: same 3-sphere + checkered floor + shadows +
// 1-bounce reflections scene, same checksum.
// Compiles under both CFabric Rust and rustc (std).

struct Sphere {
    cx: f64, cy: f64, cz: f64, r: f64,
    cr: f64, cg: f64, cb: f64, refl: f64,
}

static mut SPHERES: [Sphere; 3] = [
    Sphere { cx: 0.0, cy: 0.0, cz: 0.0, r: 0.0, cr: 0.0, cg: 0.0, cb: 0.0, refl: 0.0 },
    Sphere { cx: 0.0, cy: 0.0, cz: 0.0, r: 0.0, cr: 0.0, cg: 0.0, cb: 0.0, refl: 0.0 },
    Sphere { cx: 0.0, cy: 0.0, cz: 0.0, r: 0.0, cr: 0.0, cg: 0.0, cb: 0.0, refl: 0.0 },
];

fn clamp01(v: f64) -> f64 {
    if v < 0.0 { return 0.0; }
    if v > 1.0 { return 1.0; }
    v
}

fn trace_hit(ox: f64, oy: f64, oz: f64,
             dx: f64, dy: f64, dz: f64) -> (i64, f64) {
    let mut best_t: f64 = 1e9;
    let mut best_id: i64 = -1;

    // Checkered floor plane y = -1.0
    if dy < -1e-6 {
        let tf = (-1.0 - oy) / dy;
        if tf > 1e-4 && tf < best_t {
            best_t = tf;
            best_id = 100;
        }
    }

    let mut i: usize = 0;
    while i < 3 {
        let s = unsafe { &SPHERES[i] };
        let rx = ox - s.cx;
        let ry = oy - s.cy;
        let rz = oz - s.cz;
        let b = rx * dx + ry * dy + rz * dz;
        let c = rx * rx + ry * ry + rz * rz - s.r * s.r;
        let disc = b * b - c;
        if disc > 0.0 {
            let t = -b - disc.sqrt();
            if t > 1e-4 && t < best_t {
                best_t = t;
                best_id = i as i64;
            }
        }
        i += 1;
    }
    (best_id, best_t)
}

fn shade(ox: f64, oy: f64, oz: f64,
         dx: f64, dy: f64, dz: f64,
         depth: i64,
         rr: &mut f64, rg: &mut f64, rb: &mut f64) {
    let hit = trace_hit(ox, oy, oz, dx, dy, dz);
    let t = hit.1;
    let id = hit.0;
    if id < 0 {
        let k = clamp01(0.5 * (dy + 1.0));
        *rr = (1.0 - k) * 0.90 + k * 0.35;
        *rg = (1.0 - k) * 0.95 + k * 0.55;
        *rb = (1.0 - k) * 1.00 + k * 0.95;
        return;
    }

    let hx = ox + dx * t;
    let hy = oy + dy * t;
    let hz = oz + dz * t;
    let nx: f64;
    let ny: f64;
    let nz: f64;
    let br: f64;
    let bg: f64;
    let bb: f64;
    let refl: f64;

    if id == 100 {
        nx = 0.0; ny = 1.0; nz = 0.0;
        let chk = (((hx.floor() as i64) + (hz.floor() as i64)) & 1) != 0;
        if chk { br = 0.85; bg = 0.85; bb = 0.85; }
        else   { br = 0.15; bg = 0.15; bb = 0.18; }
        refl = 0.25;
    } else {
        let s = unsafe { &SPHERES[id as usize] };
        let invr = 1.0 / s.r;
        nx = (hx - s.cx) * invr;
        ny = (hy - s.cy) * invr;
        nz = (hz - s.cz) * invr;
        br = s.cr;
        bg = s.cg;
        bb = s.cb;
        refl = s.refl;
    }

    // Directional light
    let lx = -0.577350269;
    let ly = 0.577350269;
    let lz = -0.577350269;
    let shadow = trace_hit(hx + nx * 1e-4, hy + ny * 1e-4, hz + nz * 1e-4,
                           lx, ly, lz);
    let in_shadow = shadow.0 >= 0;

    let mut diff = clamp01(nx * lx + ny * ly + nz * lz);
    let mut spec: f64 = 0.0;
    if !in_shadow && diff > 0.0 {
        let vx = -dx;
        let vy = -dy;
        let vz = -dz;
        let hvx = lx + vx;
        let hvy = ly + vy;
        let hvz = lz + vz;
        let hlen = (hvx * hvx + hvy * hvy + hvz * hvz).sqrt();
        let ndh = clamp01((nx * hvx + ny * hvy + nz * hvz) / hlen);
        let p2 = ndh * ndh;
        let p4 = p2 * p2;
        let p8 = p4 * p4;
        let p16 = p8 * p8;
        spec = p16 * p16 * 0.6;
    }
    if in_shadow { diff = 0.0; }

    let amb = 0.14;
    let mut lr = br * (amb + 0.86 * diff) + spec;
    let mut lg = bg * (amb + 0.86 * diff) + spec;
    let mut lb = bb * (amb + 0.86 * diff) + spec;

    if depth > 0 && refl > 0.0 {
        let dn = dx * nx + dy * ny + dz * nz;
        let rx = dx - 2.0 * dn * nx;
        let ry = dy - 2.0 * dn * ny;
        let rz = dz - 2.0 * dn * nz;
        let mut fr: f64 = 0.0;
        let mut fg: f64 = 0.0;
        let mut fb: f64 = 0.0;
        shade(hx + nx * 1e-4, hy + ny * 1e-4, hz + nz * 1e-4,
              rx, ry, rz, depth - 1, &mut fr, &mut fg, &mut fb);
        let k = 1.0 - refl;
        lr = lr * k + fr * refl;
        lg = lg * k + fg * refl;
        lb = lb * k + fb * refl;
    }

    *rr = clamp01(lr);
    *rg = clamp01(lg);
    *rb = clamp01(lb);
}

fn main() {
    unsafe {
        SPHERES[0].cx =  0.0; SPHERES[0].cy =  0.0; SPHERES[0].cz = 4.0; SPHERES[0].r = 1.0;
        SPHERES[0].cr = 0.90; SPHERES[0].cg = 0.22; SPHERES[0].cb = 0.20; SPHERES[0].refl = 0.35;
        SPHERES[1].cx = -1.9; SPHERES[1].cy = -0.2; SPHERES[1].cz = 4.6; SPHERES[1].r = 0.8;
        SPHERES[1].cr = 0.20; SPHERES[1].cg = 0.78; SPHERES[1].cb = 0.35; SPHERES[1].refl = 0.30;
        SPHERES[2].cx =  1.8; SPHERES[2].cy = -0.3; SPHERES[2].cz = 3.5; SPHERES[2].r = 0.7;
        SPHERES[2].cr = 0.25; SPHERES[2].cg = 0.45; SPHERES[2].cb = 0.92; SPHERES[2].refl = 0.45;
    }

    let w: usize = 320;
    let h: usize = 200;
    let mut img: Vec<u8> = vec![0u8; w * h * 3];
    let mut checksum: u64 = 0;

    let mut y: usize = 0;
    while y < h {
        let v = (0.5 - ((y as f64) + 0.5) / (h as f64)) * 1.1;
        let mut x: usize = 0;
        while x < w {
            let u = (((x as f64) + 0.5) / (w as f64) - 0.5) * 1.76;
            let len = (u * u + v * v + 1.0).sqrt();
            let dx = u / len;
            let dy = v / len;
            let dz = 1.0 / len;
            let mut r: f64 = 0.0;
            let mut g: f64 = 0.0;
            let mut b: f64 = 0.0;
            shade(0.0, 0.2, 0.0, dx, dy, dz, 1, &mut r, &mut g, &mut b);
            let ir = (r * 255.0) as u8;
            let ig = (g * 255.0) as u8;
            let ib = (b * 255.0) as u8;
            let idx = (y * w + x) * 3;
            img[idx] = ir; img[idx + 1] = ig; img[idx + 2] = ib;
            checksum += (ir as u64) + (ig as u64) + (ib as u64);
            x += 1;
        }
        y += 1;
    }

    println!("raytracer 320x200 checksum={}", checksum);
}

const RUNS: u32 = 2000;
const PROG_LEN: usize = 16;

fn bf_exec() -> u64 {
    // Brainfuck opcodes as ASCII:
    //   '+' = 43, '-' = 45, '>' = 62, '<' = 60, '[' = 91, ']' = 93, '.' = 46
    // Program: "++++++++++[>+++<-]>." -> sets cell 1 to 30, outputs 30.
    // Equivalent scaled loop in BF:
    //   "++++++++++[>++++++++++<-]>." -> 10 * 10 = 100
    let prog: [u8; 16] = [
        43, 43, 43, 43, 43, 43, 43, 43, 43, 43, // 10x '+'
        91, 62, 43, 60, 45, 93,                 // [>+<-]
    ];
    let mut tape: [u8; 16] = [0; 16];
    let mut pc: usize = 0;
    let mut dp: usize = 0;
    let mut out: u64 = 0;
    while pc < PROG_LEN {
        let op: u8 = prog[pc];
        if op == 43 {
            tape[dp] = tape[dp] + 1;
        } else if op == 45 {
            tape[dp] = tape[dp] - 1;
        } else if op == 62 {
            dp += 1;
        } else if op == 60 {
            dp -= 1;
        } else if op == 91 {
            if tape[dp] == 0 {
                let mut depth: u32 = 1;
                while depth > 0 {
                    pc += 1;
                    if prog[pc] == 91 { depth += 1; }
                    else if prog[pc] == 93 { depth -= 1; }
                }
            }
        } else if op == 93 {
            if tape[dp] != 0 {
                let mut depth: u32 = 1;
                while depth > 0 {
                    pc -= 1;
                    if prog[pc] == 93 { depth += 1; }
                    else if prog[pc] == 91 { depth -= 1; }
                }
            }
        }
        pc += 1;
    }
    out += (tape[1] as u64) + 1;
    out
}

fn main() {
    let mut acc: u64 = 0;
    let mut r: u32 = 0;
    while r < RUNS {
        acc += bf_exec();
        r += 1;
    }
    println!("{}", acc);
}

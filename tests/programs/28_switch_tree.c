/* Switch dispatch lowering: decision tree, ranges, signedness, nesting.
 * Every sub-case prints a value; the golden output is compared against the
 * clang/gcc-compiled build by tests/differential/run_tests.py. */
#include <stdint.h>
#include <stdio.h>

static int dense(int x) {
    switch (x) {
    case 0: return 11; case 1: return 22; case 2: return 33; case 3: return 44;
    case 4: return 55; case 5: return 66; case 6: return 77; case 7: return 88;
    case 8: return 99; case 9: return 110; case 10: return 121; case 11: return 132;
    default: return -1;
    }
}

static int sparse(int x) {
    switch (x) {
    case 0: return 1;
    case 1000: return 2;
    case 999999: return 3;
    case -77: return 4;
    case 5: return 5;
    default: return 0;
    }
}

static int ranges(int x) {
    switch (x) {
    case 'a' ... 'z': return 1;
    case '0' ... '9': return 2;
    case 'A' ... 'Z': return 3;
    case 200 ... 300: return 4;
    default: return 0;
    }
}

static unsigned usearch(unsigned x) {
    switch (x) {
    case 0xFFFFFFFFu: return 1;
    case 0x7FFFFFFFu: return 2;
    case 0: return 3;
    case 42u: return 4;
    case 0x80000000u: return 5;
    default: return 0;
    }
}

static int wide(int64_t x) {
    switch (x) {
    case -4294967296LL: return 1;
    case 4294967296LL: return 2;
    case 0x7FFFFFFFFFFFFFFFLL: return 3;
    default: return 0;
    }
}

static int mid_default(int x) {
    switch (x) {
    case 1: return 10;
    default: return 99;
    case 3: return 30;
    case 5: return 50;
    }
}

static int nested_and_break(int x, int y) {
    int acc = 0;
    for (int i = 0; i < 3; i++) {
        switch (x) {
        case 1:
            switch (y) {
            case 0: acc += 100; break;
            case 1: acc += 200; continue;   /* continue targets the for loop */
            default: acc += 300;
            }
            acc += 1;
            break;
        case 2:
            if (i == 1) { acc += 5000; continue; }
            acc += 2;
            break;
        default:
            acc += 7;
            if (i == 1) goto done;
        }
        acc += 10;
    }
done:
    return acc;
}

static int fold(int x) {
    switch (2 * x + 1) {   /* constant for x == 3 */
    case 7: return 700;
    case 8: return 800;
    default: return 0;
    }
}

static char chars(signed char c) {
    switch (c) {
    case 'x': return 1;
    case 'y': return 2;
    case -1: return 3;
    default: return 0;
    }
}

int main(void) {
    for (int i = -2; i < 13; i++) printf("dense %d -> %d\n", i, dense(i));
    for (int i = -80; i < 6; i++) if (i < 0 || i > 1) printf("sparse %d -> %d\n", i, sparse(i));
    printf("sparse far -> %d\n", sparse(999999));
    printf("sparse k -> %d\n", sparse(1000));
    for (int i = 0; i < 6; i++) printf("ranges %d -> %d\n", (int)"b5Qc@"[i], ranges("b5Qc@"[i]));
    printf("ranges 250 -> %d\n", ranges(250));
    printf("ranges 301 -> %d\n", ranges(301));
    for (unsigned i = 0; i < 6; i++) {
        unsigned v[] = {0xFFFFFFFFu, 0x7FFFFFFFu, 0, 42u, 0x80000000u, 7u};
        printf("usearch %u -> %u\n", v[i], usearch(v[i]));
    }
    for (int i = 0; i < 4; i++) {
        long long v[] = {-4294967296LL, 4294967296LL, 0x7FFFFFFFFFFFFFFFLL, 5};
        printf("wide %lld -> %d\n", v[i], wide(v[i]));
    }
    for (int i = 0; i < 6; i++) printf("mid_default %d -> %d\n", i, mid_default(i));
    for (int x = 0; x < 3; x++)
        for (int y = 0; y < 3; y++)
            printf("nested(%d,%d) -> %d\n", x, y, nested_and_break(x, y));
    printf("fold -> %d\n", fold(3));
    for (int i = 0; i < 4; i++) {
        signed char c[] = {'x', 'y', -1, 'z'};
        printf("chars -> %d\n", chars(c[i]));
    }
    /* large tree: 300 singletons out of a 0..599 key space */
    long long s = 0;
    for (int i = 0; i < 600; i++) {
        int v = -1;
        switch (i) {
        case 0: v = 1; break;
        case 1: v = 2; break;
        case 2: v = 3; break;
        case 3: v = 4; break;
        case 4: v = 5; break;
        case 5: v = 6; break;
        case 6: v = 7; break;
        case 7: v = 8; break;
        case 8: v = 9; break;
        case 9: v = 10; break;
        case 10: v = 11; break;
        case 11: v = 12; break;
        case 12: v = 13; break;
        case 13: v = 14; break;
        case 14: v = 15; break;
        case 15: v = 16; break;
        case 16: v = 17; break;
        case 17: v = 18; break;
        case 18: v = 19; break;
        case 19: v = 20; break;
        case 20: v = 21; break;
        case 21: v = 22; break;
        case 22: v = 23; break;
        case 23: v = 24; break;
        case 24: v = 25; break;
        case 25: v = 26; break;
        case 26: v = 27; break;
        case 27: v = 28; break;
        case 28: v = 29; break;
        case 29: v = 30; break;
        case 30: v = 31; break;
        case 31: v = 32; break;
        case 32: v = 33; break;
        case 33: v = 34; break;
        case 34: v = 35; break;
        case 35: v = 36; break;
        case 36: v = 37; break;
        case 37: v = 38; break;
        case 38: v = 39; break;
        case 39: v = 40; break;
        case 40: v = 41; break;
        case 41: v = 42; break;
        case 42: v = 43; break;
        case 43: v = 44; break;
        case 44: v = 45; break;
        case 45: v = 46; break;
        case 46: v = 47; break;
        case 47: v = 48; break;
        case 48: v = 49; break;
        case 49: v = 50; break;
        case 50: v = 51; break;
        case 51: v = 52; break;
        case 52: v = 53; break;
        case 53: v = 54; break;
        case 54: v = 55; break;
        case 55: v = 56; break;
        case 56: v = 57; break;
        case 57: v = 58; break;
        case 58: v = 59; break;
        case 59: v = 60; break;
        case 60: v = 61; break;
        case 61: v = 62; break;
        case 62: v = 63; break;
        case 63: v = 64; break;
        case 64: v = 65; break;
        case 65: v = 66; break;
        case 66: v = 67; break;
        case 67: v = 68; break;
        case 68: v = 69; break;
        case 69: v = 70; break;
        case 70: v = 71; break;
        case 71: v = 72; break;
        case 72: v = 73; break;
        case 73: v = 74; break;
        case 74: v = 75; break;
        case 75: v = 76; break;
        case 76: v = 77; break;
        case 77: v = 78; break;
        case 78: v = 79; break;
        case 79: v = 80; break;
        case 80: v = 81; break;
        case 81: v = 82; break;
        case 82: v = 83; break;
        case 83: v = 84; break;
        case 84: v = 85; break;
        case 85: v = 86; break;
        case 86: v = 87; break;
        case 87: v = 88; break;
        case 88: v = 89; break;
        case 89: v = 90; break;
        case 90: v = 91; break;
        case 91: v = 92; break;
        case 92: v = 93; break;
        case 93: v = 94; break;
        case 94: v = 95; break;
        case 95: v = 96; break;
        case 96: v = 97; break;
        case 97: v = 98; break;
        case 98: v = 99; break;
        case 99: v = 100; break;
        case 100: v = 101; break;
        case 101: v = 102; break;
        case 102: v = 103; break;
        case 103: v = 104; break;
        case 104: v = 105; break;
        case 105: v = 106; break;
        case 106: v = 107; break;
        case 107: v = 108; break;
        case 108: v = 109; break;
        case 109: v = 110; break;
        case 110: v = 111; break;
        case 111: v = 112; break;
        case 112: v = 113; break;
        case 113: v = 114; break;
        case 114: v = 115; break;
        case 115: v = 116; break;
        case 116: v = 117; break;
        case 117: v = 118; break;
        case 118: v = 119; break;
        case 119: v = 120; break;
        case 120: v = 121; break;
        case 121: v = 122; break;
        case 122: v = 123; break;
        case 123: v = 124; break;
        case 124: v = 125; break;
        case 125: v = 126; break;
        case 126: v = 127; break;
        case 127: v = 128; break;
        case 128: v = 129; break;
        case 129: v = 130; break;
        case 130: v = 131; break;
        case 131: v = 132; break;
        case 132: v = 133; break;
        case 133: v = 134; break;
        case 134: v = 135; break;
        case 135: v = 136; break;
        case 136: v = 137; break;
        case 137: v = 138; break;
        case 138: v = 139; break;
        case 139: v = 140; break;
        case 140: v = 141; break;
        case 141: v = 142; break;
        case 142: v = 143; break;
        case 143: v = 144; break;
        case 144: v = 145; break;
        case 145: v = 146; break;
        case 146: v = 147; break;
        case 147: v = 148; break;
        case 148: v = 149; break;
        case 149: v = 150; break;
        case 150: v = 151; break;
        case 151: v = 152; break;
        case 152: v = 153; break;
        case 153: v = 154; break;
        case 154: v = 155; break;
        case 155: v = 156; break;
        case 156: v = 157; break;
        case 157: v = 158; break;
        case 158: v = 159; break;
        case 159: v = 160; break;
        case 160: v = 161; break;
        case 161: v = 162; break;
        case 162: v = 163; break;
        case 163: v = 164; break;
        case 164: v = 165; break;
        case 165: v = 166; break;
        case 166: v = 167; break;
        case 167: v = 168; break;
        case 168: v = 169; break;
        case 169: v = 170; break;
        case 170: v = 171; break;
        case 171: v = 172; break;
        case 172: v = 173; break;
        case 173: v = 174; break;
        case 174: v = 175; break;
        case 175: v = 176; break;
        case 176: v = 177; break;
        case 177: v = 178; break;
        case 178: v = 179; break;
        case 179: v = 180; break;
        case 180: v = 181; break;
        case 181: v = 182; break;
        case 182: v = 183; break;
        case 183: v = 184; break;
        case 184: v = 185; break;
        case 185: v = 186; break;
        case 186: v = 187; break;
        case 187: v = 188; break;
        case 188: v = 189; break;
        case 189: v = 190; break;
        case 190: v = 191; break;
        case 191: v = 192; break;
        case 192: v = 193; break;
        case 193: v = 194; break;
        case 194: v = 195; break;
        case 195: v = 196; break;
        case 196: v = 197; break;
        case 197: v = 198; break;
        case 198: v = 199; break;
        case 199: v = 200; break;
        case 200: v = 201; break;
        case 201: v = 202; break;
        case 202: v = 203; break;
        case 203: v = 204; break;
        case 204: v = 205; break;
        case 205: v = 206; break;
        case 206: v = 207; break;
        case 207: v = 208; break;
        case 208: v = 209; break;
        case 209: v = 210; break;
        case 210: v = 211; break;
        case 211: v = 212; break;
        case 212: v = 213; break;
        case 213: v = 214; break;
        case 214: v = 215; break;
        case 215: v = 216; break;
        case 216: v = 217; break;
        case 217: v = 218; break;
        case 218: v = 219; break;
        case 219: v = 220; break;
        case 220: v = 221; break;
        case 221: v = 222; break;
        case 222: v = 223; break;
        case 223: v = 224; break;
        case 224: v = 225; break;
        case 225: v = 226; break;
        case 226: v = 227; break;
        case 227: v = 228; break;
        case 228: v = 229; break;
        case 229: v = 230; break;
        case 230: v = 231; break;
        case 231: v = 232; break;
        case 232: v = 233; break;
        case 233: v = 234; break;
        case 234: v = 235; break;
        case 235: v = 236; break;
        case 236: v = 237; break;
        case 237: v = 238; break;
        case 238: v = 239; break;
        case 239: v = 240; break;
        case 240: v = 241; break;
        case 241: v = 242; break;
        case 242: v = 243; break;
        case 243: v = 244; break;
        case 244: v = 245; break;
        case 245: v = 246; break;
        case 246: v = 247; break;
        case 247: v = 248; break;
        case 248: v = 249; break;
        case 249: v = 250; break;
        case 250: v = 251; break;
        case 251: v = 252; break;
        case 252: v = 253; break;
        case 253: v = 254; break;
        case 254: v = 255; break;
        case 255: v = 256; break;
        case 256: v = 257; break;
        case 257: v = 258; break;
        case 258: v = 259; break;
        case 259: v = 260; break;
        case 260: v = 261; break;
        case 261: v = 262; break;
        case 262: v = 263; break;
        case 263: v = 264; break;
        case 264: v = 265; break;
        case 265: v = 266; break;
        case 266: v = 267; break;
        case 267: v = 268; break;
        case 268: v = 269; break;
        case 269: v = 270; break;
        case 270: v = 271; break;
        case 271: v = 272; break;
        case 272: v = 273; break;
        case 273: v = 274; break;
        case 274: v = 275; break;
        case 275: v = 276; break;
        case 276: v = 277; break;
        case 277: v = 278; break;
        case 278: v = 279; break;
        case 279: v = 280; break;
        case 280: v = 281; break;
        case 281: v = 282; break;
        case 282: v = 283; break;
        case 283: v = 284; break;
        case 284: v = 285; break;
        case 285: v = 286; break;
        case 286: v = 287; break;
        case 287: v = 288; break;
        case 288: v = 289; break;
        case 289: v = 290; break;
        case 290: v = 291; break;
        case 291: v = 292; break;
        case 292: v = 293; break;
        case 293: v = 294; break;
        case 294: v = 295; break;
        case 295: v = 296; break;
        case 296: v = 297; break;
        case 297: v = 298; break;
        case 298: v = 299; break;
        case 299: v = 300; break;
        case 300: v = 301; break;
        case 301: v = 302; break;
        case 302: v = 303; break;
        case 303: v = 304; break;
        case 304: v = 305; break;
        case 305: v = 306; break;
        case 306: v = 307; break;
        case 307: v = 308; break;
        case 308: v = 309; break;
        case 309: v = 310; break;
        case 310: v = 311; break;
        case 311: v = 312; break;
        case 312: v = 313; break;
        case 313: v = 314; break;
        case 314: v = 315; break;
        case 315: v = 316; break;
        case 316: v = 317; break;
        case 317: v = 318; break;
        case 318: v = 319; break;
        case 319: v = 320; break;
        case 320: v = 321; break;
        case 321: v = 322; break;
        case 322: v = 323; break;
        case 323: v = 324; break;
        case 324: v = 325; break;
        case 325: v = 326; break;
        case 326: v = 327; break;
        case 327: v = 328; break;
        case 328: v = 329; break;
        case 329: v = 330; break;
        case 330: v = 331; break;
        case 331: v = 332; break;
        case 332: v = 333; break;
        case 333: v = 334; break;
        case 334: v = 335; break;
        case 335: v = 336; break;
        case 336: v = 337; break;
        case 337: v = 338; break;
        case 338: v = 339; break;
        case 339: v = 340; break;
        case 340: v = 341; break;
        case 341: v = 342; break;
        case 342: v = 343; break;
        case 343: v = 344; break;
        case 344: v = 345; break;
        case 345: v = 346; break;
        case 346: v = 347; break;
        case 347: v = 348; break;
        case 348: v = 349; break;
        case 349: v = 350; break;
        case 350: v = 351; break;
        case 351: v = 352; break;
        case 352: v = 353; break;
        case 353: v = 354; break;
        case 354: v = 355; break;
        case 355: v = 356; break;
        case 356: v = 357; break;
        case 357: v = 358; break;
        case 358: v = 359; break;
        case 359: v = 360; break;
        case 360: v = 361; break;
        case 361: v = 362; break;
        case 362: v = 363; break;
        case 363: v = 364; break;
        case 364: v = 365; break;
        case 365: v = 366; break;
        case 366: v = 367; break;
        case 367: v = 368; break;
        case 368: v = 369; break;
        case 369: v = 370; break;
        case 370: v = 371; break;
        case 371: v = 372; break;
        case 372: v = 373; break;
        case 373: v = 374; break;
        case 374: v = 375; break;
        case 375: v = 376; break;
        case 376: v = 377; break;
        case 377: v = 378; break;
        case 378: v = 379; break;
        case 379: v = 380; break;
        case 380: v = 381; break;
        case 381: v = 382; break;
        case 382: v = 383; break;
        case 383: v = 384; break;
        case 384: v = 385; break;
        case 385: v = 386; break;
        case 386: v = 387; break;
        case 387: v = 388; break;
        case 388: v = 389; break;
        case 389: v = 390; break;
        case 390: v = 391; break;
        case 391: v = 392; break;
        case 392: v = 393; break;
        case 393: v = 394; break;
        case 394: v = 395; break;
        case 395: v = 396; break;
        case 396: v = 397; break;
        case 397: v = 398; break;
        case 398: v = 399; break;
        case 399: v = 400; break;
        case 400: v = 401; break;
        case 401: v = 402; break;
        case 402: v = 403; break;
        case 403: v = 404; break;
        case 404: v = 405; break;
        case 405: v = 406; break;
        case 406: v = 407; break;
        case 407: v = 408; break;
        case 408: v = 409; break;
        case 409: v = 410; break;
        case 410: v = 411; break;
        case 411: v = 412; break;
        case 412: v = 413; break;
        case 413: v = 414; break;
        case 414: v = 415; break;
        case 415: v = 416; break;
        case 416: v = 417; break;
        case 417: v = 418; break;
        case 418: v = 419; break;
        case 419: v = 420; break;
        case 420: v = 421; break;
        case 421: v = 422; break;
        case 422: v = 423; break;
        case 423: v = 424; break;
        case 424: v = 425; break;
        case 425: v = 426; break;
        case 426: v = 427; break;
        case 427: v = 428; break;
        case 428: v = 429; break;
        case 429: v = 430; break;
        case 430: v = 431; break;
        case 431: v = 432; break;
        case 432: v = 433; break;
        case 433: v = 434; break;
        case 434: v = 435; break;
        case 435: v = 436; break;
        case 436: v = 437; break;
        case 437: v = 438; break;
        case 438: v = 439; break;
        case 439: v = 440; break;
        case 440: v = 441; break;
        case 441: v = 442; break;
        case 442: v = 443; break;
        case 443: v = 444; break;
        case 444: v = 445; break;
        case 445: v = 446; break;
        case 446: v = 447; break;
        case 447: v = 448; break;
        case 448: v = 449; break;
        case 449: v = 450; break;
        case 450: v = 451; break;
        case 451: v = 452; break;
        case 452: v = 453; break;
        case 453: v = 454; break;
        case 454: v = 455; break;
        case 455: v = 456; break;
        case 456: v = 457; break;
        case 457: v = 458; break;
        case 458: v = 459; break;
        case 459: v = 460; break;
        case 460: v = 461; break;
        case 461: v = 462; break;
        case 462: v = 463; break;
        case 463: v = 464; break;
        case 464: v = 465; break;
        case 465: v = 466; break;
        case 466: v = 467; break;
        case 467: v = 468; break;
        case 468: v = 469; break;
        case 469: v = 470; break;
        case 470: v = 471; break;
        case 471: v = 472; break;
        case 472: v = 473; break;
        case 473: v = 474; break;
        case 474: v = 475; break;
        case 475: v = 476; break;
        case 476: v = 477; break;
        case 477: v = 478; break;
        case 478: v = 479; break;
        case 479: v = 480; break;
        case 480: v = 481; break;
        case 481: v = 482; break;
        case 482: v = 483; break;
        case 483: v = 484; break;
        case 484: v = 485; break;
        case 485: v = 486; break;
        case 486: v = 487; break;
        case 487: v = 488; break;
        case 488: v = 489; break;
        case 489: v = 490; break;
        case 490: v = 491; break;
        case 491: v = 492; break;
        case 492: v = 493; break;
        case 493: v = 494; break;
        case 494: v = 495; break;
        case 495: v = 496; break;
        case 496: v = 497; break;
        case 497: v = 498; break;
        case 498: v = 499; break;
        case 499: v = 500; break;
        case 500: v = 501; break;
        case 501: v = 502; break;
        case 502: v = 503; break;
        case 503: v = 504; break;
        case 504: v = 505; break;
        case 505: v = 506; break;
        case 506: v = 507; break;
        case 507: v = 508; break;
        case 508: v = 509; break;
        case 509: v = 510; break;
        case 510: v = 511; break;
        case 511: v = 512; break;
        case 512: v = 513; break;
        case 513: v = 514; break;
        case 514: v = 515; break;
        case 515: v = 516; break;
        case 516: v = 517; break;
        case 517: v = 518; break;
        case 518: v = 519; break;
        case 519: v = 520; break;
        case 520: v = 521; break;
        case 521: v = 522; break;
        case 522: v = 523; break;
        case 523: v = 524; break;
        case 524: v = 525; break;
        case 525: v = 526; break;
        case 526: v = 527; break;
        case 527: v = 528; break;
        case 528: v = 529; break;
        case 529: v = 530; break;
        case 530: v = 531; break;
        case 531: v = 532; break;
        case 532: v = 533; break;
        case 533: v = 534; break;
        case 534: v = 535; break;
        case 535: v = 536; break;
        case 536: v = 537; break;
        case 537: v = 538; break;
        case 538: v = 539; break;
        case 539: v = 540; break;
        case 540: v = 541; break;
        case 541: v = 542; break;
        case 542: v = 543; break;
        case 543: v = 544; break;
        case 544: v = 545; break;
        case 545: v = 546; break;
        case 546: v = 547; break;
        case 547: v = 548; break;
        case 548: v = 549; break;
        case 549: v = 550; break;
        case 550: v = 551; break;
        case 551: v = 552; break;
        case 552: v = 553; break;
        case 553: v = 554; break;
        case 554: v = 555; break;
        case 555: v = 556; break;
        case 556: v = 557; break;
        case 557: v = 558; break;
        case 558: v = 559; break;
        case 559: v = 560; break;
        }
        s += v;
    }
    printf("large sum -> %lld\n", s);
    return 0;
}

// SPDX-License-Identifier: MIT
//
// OmerataOS kernel Rust module: omerta-inflate
//   A freestanding gzip (RFC 1952) + DEFLATE (RFC 1951) decoder.
//
// Compiled by build.sh with:
//   rustc --edition 2021 --target i586-unknown-linux-gnu --crate-type=lib \
//         --emit=obj -C opt-level=s -C panic=abort \
//         -C relocation-model=static -C code-model=small
// and linked straight into kernel.elf (see kernel/link.ld).  No allocator,
// no libc: the Huffman tables come from the kernel heap (kmalloc/kfree) and
// the only external helpers are memcpy/memset supplied by kernel/string.c.
//
// Exported C ABI:
//   int  omerta_gunzip(const uint8_t *src, uint32_t slen, uint8_t *dst,
//                      uint32_t dcap, uint32_t *outlen);
//          0 on success, negative OMERTA_GZ_* code on failure.
//   const uint8_t *omerta_rust_version(uint32_t *len);
//   const uint8_t *omerta_rust_gzip_sample(uint32_t *len);
//   int  omerta_rust_selftest(void);   (0 = all three block types pass)

#![no_std]
#![allow(dead_code)]

use core::panic::PanicInfo;

extern "C" {
    fn kmalloc(size: usize) -> *mut u8;
    fn kfree(p: *mut u8);
    fn omerta_rust_panic(file: *const u8, flen: u32, line: u32);
}

/// gzip container / header malformed
pub const ERR_HDR: i32 = -2;
/// deflate stream malformed
pub const ERR_DATA: i32 = -3;
/// output buffer too small
pub const ERR_FULL: i32 = -4;
/// CRC32 or ISIZE mismatch
pub const ERR_CRC: i32 = -5;
/// input truncated
pub const ERR_TRUNC: i32 = -6;
/// heap exhausted while allocating Huffman tables
pub const ERR_MEM: i32 = -7;
/// bad arguments
pub const ERR_ARGS: i32 = -1;

#[panic_handler]
fn panic(info: &PanicInfo) -> ! {
    if let Some(loc) = info.location() {
        let f = loc.file().as_bytes();
        unsafe { omerta_rust_panic(f.as_ptr(), f.len() as u32, loc.line()); }
    } else {
        unsafe { omerta_rust_panic(b"?".as_ptr(), 1, 0); }
    }
    loop {
        unsafe {
            core::arch::asm!("cli");
            core::arch::asm!("hlt");
        }
    }
}

const MAXBITS: usize = 15;

#[repr(C)]
struct Huff {
    count: [u16; MAXBITS + 1],
    symbol: [u16; 288],
}

#[repr(C)]
struct Tables {
    lit: Huff,
    dist: Huff,
    cl: Huff,
}

struct BitIn<'a> {
    data: &'a [u8],
    pos: usize,
    bit: u32,
    nb: u32,
}

impl<'a> BitIn<'a> {
    fn new(data: &'a [u8]) -> Self {
        BitIn { data, pos: 0, bit: 0, nb: 0 }
    }

    #[inline]
    fn read_bits(&mut self, n: u32) -> Option<u32> {
        while self.nb < n {
            if self.pos >= self.data.len() {
                return None;
            }
            self.bit |= (self.data[self.pos] as u32) << self.nb;
            self.pos += 1;
            self.nb += 8;
        }
        let v = self.bit & ((1u32 << n) - 1);
        self.bit >>= n;
        self.nb -= n;
        Some(v)
    }

    #[inline]
    fn align(&mut self) {
        let r = self.nb & 7;
        self.bit >>= r;
        self.nb -= r;
    }
}

/// Canonical Huffman decode, following the puff.c scheme: codes arrive
/// most-significant bit first even though the byte stream is LSB first.
fn decode(br: &mut BitIn, h: &Huff) -> Option<u16> {
    let mut code: i32 = 0;
    let mut first: i32 = 0;
    let mut index: i32 = 0;
    let mut len: usize = 1;
    while len <= MAXBITS {
        code |= br.read_bits(1)? as i32;
        let cnt = h.count[len] as i32;
        if code - cnt < first {
            let sym = (index + (code - first)) as usize;
            if sym >= 288 {
                return None;
            }
            return Some(h.symbol[sym]);
        }
        index += cnt;
        first += cnt;
        first <<= 1;
        code <<= 1;
        len += 1;
    }
    None
}

fn build(lengths: &[u16], h: &mut Huff) -> bool {
    for c in h.count.iter_mut() {
        *c = 0;
    }
    for &l in lengths {
        if l as usize > MAXBITS {
            return false;
        }
        h.count[l as usize] += 1;
    }
    /* over-subscribed code set? */
    let mut left: i32 = 1;
    for len in 1..=MAXBITS {
        left <<= 1;
        left -= h.count[len] as i32;
        if left < 0 {
            return false;
        }
    }
    let mut offs = [0u16; MAXBITS + 1];
    let mut sum: u16 = 0;
    for len in 1..=MAXBITS {
        offs[len] = sum;
        sum += h.count[len];
    }
    for (sym, &l) in lengths.iter().enumerate() {
        let lu = l as usize;
        if lu != 0 {
            let idx = offs[lu] as usize;
            if idx >= 288 {
                return false;
            }
            h.symbol[idx] = sym as u16;
            offs[lu] += 1;
        }
    }
    true
}

const LEN_BASE: [u16; 29] = [
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59,
    67, 83, 99, 115, 131, 163, 195, 227, 258,
];
const LEN_EXTRA: [u8; 29] = [
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0,
];
const DIST_BASE: [u16; 30] = [
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769,
    1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577,
];
const DIST_EXTRA: [u8; 30] = [
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13,
];
const CL_ORDER: [u8; 19] = [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15];

fn fixed_tables(lit: &mut Huff, dist: &mut Huff) -> bool {
    let mut l = [0u16; 288];
    let mut i = 0usize;
    while i < 144 { l[i] = 8; i += 1; }
    while i < 256 { l[i] = 9; i += 1; }
    while i < 280 { l[i] = 7; i += 1; }
    while i < 288 { l[i] = 8; i += 1; }
    if !build(&l, lit) {
        return false;
    }
    let d = [5u16; 32];
    build(&d, dist)
}

fn inflate_huff(
    br: &mut BitIn,
    lit: &Huff,
    dist: &Huff,
    out: &mut [u8],
    outn: &mut usize,
) -> Result<(), i32> {
    loop {
        let sym = decode(br, lit).ok_or(ERR_DATA)?;
        if sym < 256 {
            if *outn >= out.len() {
                return Err(ERR_FULL);
            }
            out[*outn] = sym as u8;
            *outn += 1;
        } else if sym == 256 {
            return Ok(());
        } else {
            let li = (sym - 257) as usize;
            if li >= 29 {
                return Err(ERR_DATA);
            }
            let lextra = br.read_bits(LEN_EXTRA[li] as u32).ok_or(ERR_TRUNC)? as usize;
            let length = LEN_BASE[li] as usize + lextra;
            let ds = decode(br, dist).ok_or(ERR_DATA)? as usize;
            if ds >= 30 {
                return Err(ERR_DATA);
            }
            let dextra = br.read_bits(DIST_EXTRA[ds] as u32).ok_or(ERR_TRUNC)? as usize;
            let d = DIST_BASE[ds] as usize + dextra;
            if d > *outn {
                return Err(ERR_DATA);
            }
            if *outn + length > out.len() {
                return Err(ERR_FULL);
            }
            let mut p = *outn - d;
            for _ in 0..length {
                out[*outn] = out[p];
                *outn += 1;
                p += 1;
            }
        }
    }
}

fn inflate(
    src: &[u8],
    start: usize,
    end: usize,
    dst: &mut [u8],
    t: &mut Tables,
) -> Result<usize, i32> {
    let mut br = BitIn::new(&src[start..end]);
    let mut outn = 0usize;
    loop {
        let last = br.read_bits(1).ok_or(ERR_TRUNC)?;
        let btype = br.read_bits(2).ok_or(ERR_TRUNC)?;
        match btype {
            0 => {
                /* stored (uncompressed) block */
                br.align();
                let len = br.read_bits(16).ok_or(ERR_TRUNC)? as usize;
                let nlen = br.read_bits(16).ok_or(ERR_TRUNC)? as usize;
                if (len ^ 0xFFFF) != nlen {
                    return Err(ERR_DATA);
                }
                if outn + len > dst.len() {
                    return Err(ERR_FULL);
                }
                for _ in 0..len {
                    dst[outn] = br.read_bits(8).ok_or(ERR_TRUNC)? as u8;
                    outn += 1;
                }
            }
            1 => {
                if !fixed_tables(&mut t.lit, &mut t.dist) {
                    return Err(ERR_DATA);
                }
                inflate_huff(&mut br, &t.lit, &t.dist, dst, &mut outn)?;
            }
            2 => {
                let hlit = br.read_bits(5).ok_or(ERR_TRUNC)? as usize + 257;
                let hdist = br.read_bits(5).ok_or(ERR_TRUNC)? as usize + 1;
                let hclen = br.read_bits(4).ok_or(ERR_TRUNC)? as usize + 4;
                if hlit > 286 || hdist > 30 {
                    return Err(ERR_DATA);
                }
                let mut cl = [0u16; 19];
                for k in 0..hclen {
                    let idx = CL_ORDER[k] as usize;
                    cl[idx] = br.read_bits(3).ok_or(ERR_TRUNC)? as u16;
                }
                if !build(&cl, &mut t.cl) {
                    return Err(ERR_DATA);
                }
                let mut lens = [0u16; 320];
                let total = hlit + hdist;
                let mut n = 0usize;
                while n < total {
                    let sym = decode(&mut br, &t.cl).ok_or(ERR_DATA)?;
                    let (val, rep) = match sym {
                        0..=15 => {
                            lens[n] = sym;
                            n += 1;
                            continue;
                        }
                        16 => {
                            if n == 0 {
                                return Err(ERR_DATA);
                            }
                            let r = br.read_bits(2).ok_or(ERR_TRUNC)? as usize + 3;
                            (lens[n - 1], r)
                        }
                        17 => (0u16, br.read_bits(3).ok_or(ERR_TRUNC)? as usize + 3),
                        18 => (0u16, br.read_bits(7).ok_or(ERR_TRUNC)? as usize + 11),
                        _ => return Err(ERR_DATA),
                    };
                    if n + rep > total {
                        return Err(ERR_DATA);
                    }
                    for _ in 0..rep {
                        lens[n] = val;
                        n += 1;
                    }
                }
                if lens[256] == 0 {
                    return Err(ERR_DATA);
                }
                if !build(&lens[..hlit], &mut t.lit) {
                    return Err(ERR_DATA);
                }
                if !build(&lens[hlit..total], &mut t.dist) {
                    return Err(ERR_DATA);
                }
                inflate_huff(&mut br, &t.lit, &t.dist, dst, &mut outn)?;
            }
            _ => return Err(ERR_DATA),
        }
        if last != 0 {
            break;
        }
    }
    Ok(outn)
}

fn crc32(data: &[u8]) -> u32 {
    let mut c: u32 = 0xFFFF_FFFF;
    for &b in data {
        c ^= b as u32;
        let mut k = 0;
        while k < 8 {
            c = if c & 1 != 0 { (c >> 1) ^ 0xEDB8_8320 } else { c >> 1 };
            k += 1;
        }
    }
    !c
}

fn le32(b: &[u8], at: usize) -> u32 {
    (b[at] as u32) | ((b[at + 1] as u32) << 8) | ((b[at + 2] as u32) << 16) | ((b[at + 3] as u32) << 24)
}

fn gunzip(src: &[u8], dst: &mut [u8]) -> Result<usize, i32> {
    if src.len() < 18 {
        return Err(ERR_HDR);
    }
    if src[0] != 0x1f || src[1] != 0x8b || src[2] != 8 {
        return Err(ERR_HDR);
    }
    let flg = src[3];
    if flg & 0xE0 != 0 {
        return Err(ERR_HDR);
    }
    let mut i = 10usize;
    if flg & 0x04 != 0 {
        /* FEXTRA */
        if i + 2 > src.len() {
            return Err(ERR_TRUNC);
        }
        let xlen = (src[i] as usize) | ((src[i + 1] as usize) << 8);
        i += 2 + xlen;
    }
    if flg & 0x08 != 0 {
        /* FNAME */
        while i < src.len() && src[i] != 0 { i += 1; }
        i += 1;
    }
    if flg & 0x10 != 0 {
        /* FCOMMENT */
        while i < src.len() && src[i] != 0 { i += 1; }
        i += 1;
    }
    if flg & 0x02 != 0 {
        /* FHCRC */
        i += 2;
    }
    if i + 8 > src.len() {
        return Err(ERR_TRUNC);
    }
    let body_end = src.len() - 8;
    if i > body_end {
        return Err(ERR_HDR);
    }

    let tsize = core::mem::size_of::<Tables>();
    let mem = unsafe { kmalloc(tsize) };
    if mem.is_null() {
        return Err(ERR_MEM);
    }
    unsafe { core::ptr::write_bytes(mem, 0, tsize); }
    let tables = unsafe { &mut *(mem as *mut Tables) };

    let res = inflate(src, i, body_end, dst, tables);
    unsafe { kfree(mem); }
    let n = res?;

    let crc_want = le32(src, body_end);
    let isize_want = le32(src, body_end + 4);
    if crc32(&dst[..n]) != crc_want {
        return Err(ERR_CRC);
    }
    if (n as u32) != isize_want {
        return Err(ERR_CRC);
    }
    Ok(n)
}

/* ---- exported C ABI ------------------------------------------------------ */

#[no_mangle]
pub unsafe extern "C" fn omerta_gunzip(
    src: *const u8,
    slen: u32,
    dst: *mut u8,
    dcap: u32,
    outlen: *mut u32,
) -> i32 {
    if src.is_null() || dst.is_null() || outlen.is_null() {
        return ERR_ARGS;
    }
    let s = core::slice::from_raw_parts(src, slen as usize);
    let d = core::slice::from_raw_parts_mut(dst, dcap as usize);
    match gunzip(s, d) {
        Ok(n) => {
            *outlen = n as u32;
            0
        }
        Err(e) => {
            *outlen = 0;
            e
        }
    }
}

static RUSTC_VER: &[u8] = match option_env!("OMERTA_RUSTC_VER") {
    Some(v) => v.as_bytes(),
    None => b"unknown",
};

static SAMPLE_DYN: [u8; 100] = [
    0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x03, 0xf3, 0xcf, 0x4d, 0x2d, 0x4a, 0x2c,
    0x49, 0xf4, 0x0f, 0x56, 0x28, 0x2a, 0x2d, 0x2e, 0x51, 0x48, 0xaf, 0xca, 0x2c, 0x50, 0xc8, 0xcd,
    0x4f, 0x29, 0xcd, 0x49, 0xb5, 0x52, 0x28, 0xc9, 0x48, 0x55, 0x28, 0x2c, 0xcd, 0x4c, 0xce, 0x56,
    0x48, 0x2a, 0xca, 0x2f, 0xcf, 0x53, 0x48, 0xcb, 0xaf, 0x50, 0xc8, 0x2a, 0xcd, 0x2d, 0x28, 0x56,
    0xc8, 0x2f, 0x4b, 0x2d, 0x02, 0x4b, 0xe7, 0x24, 0x56, 0x55, 0x2a, 0xa4, 0xe4, 0xa7, 0xeb, 0x29,
    0xf8, 0x8f, 0x1a, 0x34, 0x6a, 0xd0, 0xa8, 0x41, 0xf8, 0x0c, 0x02, 0x00, 0x3c, 0x9c, 0x01, 0x62,
    0x6c, 0x03, 0x00, 0x00,
];

static SAMPLE_FIXED: [u8; 46] = [
    0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0xf3, 0xcf, 0x4d, 0x2d, 0x4a, 0x2c,
    0x49, 0xf4, 0x0f, 0x56, 0x28, 0x2a, 0x2d, 0x2e, 0x51, 0xc8, 0xcc, 0x4b, 0xcb, 0x49, 0x2c, 0x49,
    0x55, 0xc8, 0xcf, 0xe6, 0x02, 0x00, 0xd6, 0x85, 0x12, 0x83, 0x1a, 0x00, 0x00, 0x00,
];

static SAMPLE_STORED: [u8; 80] = [
    0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x03, 0x01, 0x39, 0x00, 0xc6, 0xff, 0x73,
    0x74, 0x6f, 0x72, 0x65, 0x64, 0x20, 0x62, 0x6c, 0x6f, 0x63, 0x6b, 0x20, 0x74, 0x65, 0x73, 0x74,
    0x3a, 0x20, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x4b, 0x4c, 0x4d, 0x4e,
    0x4f, 0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x20, 0x30, 0x31, 0x32,
    0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x0a, 0x6a, 0x84, 0x41, 0x73, 0x39, 0x00, 0x00, 0x00,
];

#[no_mangle]
pub unsafe extern "C" fn omerta_rust_version(len: *mut u32) -> *const u8 {
    if !len.is_null() {
        *len = RUSTC_VER.len() as u32;
    }
    RUSTC_VER.as_ptr()
}

#[no_mangle]
pub unsafe extern "C" fn omerta_rust_gzip_sample(len: *mut u32) -> *const u8 {
    if !len.is_null() {
        *len = SAMPLE_DYN.len() as u32;
    }
    SAMPLE_DYN.as_ptr()
}

/// Runs gunzip over embedded fixed / dynamic / stored-block vectors and checks
/// the decoded bytes (the decoder itself verifies CRC32 + ISIZE).
#[no_mangle]
pub extern "C" fn omerta_rust_selftest() -> i32 {
    let mut out = [0u8; 1024];
    let n = match gunzip(&SAMPLE_DYN, &mut out) {
        Ok(n) => n,
        Err(e) => return 100 - e,
    };
    if n != 876 {
        return 1;
    }
    let pat = b"OmerataOS rust gzip module: the quick brown fox jumps over the lazy dog. ";
    let mut i = 0;
    while i < n {
        if out[i] != pat[i % pat.len()] {
            return 2;
        }
        i += 1;
    }
    let n2 = match gunzip(&SAMPLE_FIXED, &mut out) {
        Ok(n) => n,
        Err(e) => return 110 - e,
    };
    let want2 = b"OmerataOS rust inflate ok\n";
    if n2 != want2.len() {
        return 3;
    }
    let mut i = 0;
    while i < n2 {
        if out[i] != want2[i] {
            return 4;
        }
        i += 1;
    }
    let n3 = match gunzip(&SAMPLE_STORED, &mut out) {
        Ok(n) => n,
        Err(e) => return 120 - e,
    };
    let want3 = b"stored block test: ABCDEFGHIJKLMNOPQRSTUVWXYZ 0123456789\n";
    if n3 != want3.len() {
        return 5;
    }
    let mut i = 0;
    while i < n3 {
        if out[i] != want3[i] {
            return 6;
        }
        i += 1;
    }
    0
}

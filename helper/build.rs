// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later

use std::path::PathBuf;

const PROTO: &str = "../protocol/kensa.proto";

// FNV-1a 64; src/protocol/SchemaId.h.in computes the same function over the same bytes, and a test of the helper compares the result with the file
fn fnv1a64(bytes: &[u8]) -> u64 {
    bytes.iter().fold(0xcbf2_9ce4_8422_2325, |hash, &byte| {
        (hash ^ u64::from(byte)).wrapping_mul(0x0100_0000_01b3)
    })
}

fn main() -> Result<(), Box<dyn std::error::Error>> {
    println!("cargo:rerun-if-changed={PROTO}");
    let out = PathBuf::from(std::env::var("OUT_DIR")?);
    std::fs::write(
        out.join("schema_id.rs"),
        format!("{:#018x}_u64", fnv1a64(&std::fs::read(PROTO)?)),
    )?;
    // protoc comes from PROTOC or the PATH; the descriptor set drives the renderer of the golden frames in the tests
    prost_build::Config::new()
        .file_descriptor_set_path(out.join("kensa.descriptor"))
        .compile_protos(&[PROTO], &["../protocol"])?;
    Ok(())
}

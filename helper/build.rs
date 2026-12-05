// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later

fn main() -> Result<(), Box<dyn std::error::Error>> {
    println!("cargo:rerun-if-changed=../protocol/kensa.proto");
    // protoc comes from PROTOC or the PATH
    prost_build::compile_protos(&["../protocol/kensa.proto"], &["../protocol"])?;
    Ok(())
}

// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#[cfg_attr(
    not(test),
    expect(
        dead_code,
        reason = "the sampler that reads every field is not written yet"
    )
)]
pub mod proc;
pub mod system;

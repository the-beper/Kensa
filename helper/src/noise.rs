// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//! The random input of the tests that feed noise to parsers and decoders: a fixed seed that `KENSA_FUZZ_SEED` changes for a new run, a small linear congruential generator, and rounds that `KENSA_FUZZ_ROUNDS` multiplies for a long run

pub struct Noise(u64);

impl Noise {
    /// The generator of a test with its own `base` seed, mixed with `KENSA_FUZZ_SEED` as in `tests/Noise.h`: the same value draws the same inputs, and 0 (unset or not a whole number) leaves `base` unchanged
    pub fn seeded(base: u64) -> Self {
        let text = std::env::var("KENSA_FUZZ_SEED").ok();
        Self(base ^ run_seed(text.as_deref()).wrapping_mul(0x9e37_79b9_7f4a_7c15))
    }

    pub fn draw(&mut self) -> u64 {
        self.0 = self
            .0
            .wrapping_mul(6_364_136_223_846_793_005)
            .wrapping_add(1_442_695_040_888_963_407);
        self.0 >> 33
    }

    pub fn below(&mut self, bound: usize) -> usize {
        (self.draw() % bound.max(1) as u64) as usize
    }

    pub fn bytes(&mut self, len: usize) -> Vec<u8> {
        (0..len).map(|_| (self.draw() >> 8) as u8).collect()
    }

    pub fn pick<T: Copy>(&mut self, items: &[T]) -> T {
        items[self.below(items.len())]
    }

    /// A token of up to `max` bytes drawn from `alphabet`
    pub fn token(&mut self, alphabet: &[u8], max: usize) -> Vec<u8> {
        let len = self.below(max + 1);
        (0..len).map(|_| self.pick(alphabet)).collect()
    }
}

/// The run number of `KENSA_FUZZ_SEED`: a non-negative whole number, with surrounding spaces ignored as `tests/Noise.h` does, and 0 for anything else, which keeps the fixed seeds
fn run_seed(text: Option<&str>) -> u64 {
    text.and_then(|text| text.trim().parse::<u64>().ok())
        .unwrap_or(0)
}

/// Rounds of a random-input test, times the optional `KENSA_FUZZ_ROUNDS` for a long run: clamped to 1 to 10000, and 1 when it is unset or not a whole number, as in `tests/Noise.h`
pub fn fuzz_rounds(base: u32) -> u32 {
    let factor = std::env::var("KENSA_FUZZ_ROUNDS")
        .ok()
        .and_then(|text| text.parse::<i32>().ok())
        .unwrap_or(1)
        .clamp(1, 10_000);
    base.saturating_mul(u32::try_from(factor).unwrap_or(1))
}

/// Up to `max` pieces in a row, with now and then a few random bytes between them, so that the text has the syntax a parser expects and breaks it in places
pub fn assemble<P: AsRef<[u8]>>(noise: &mut Noise, pieces: &[P], max: usize) -> Vec<u8> {
    let mut text = Vec::new();
    for _ in 0..noise.below(max + 1) {
        if noise.below(8) == 0 {
            let len = noise.below(5);
            text.extend(noise.bytes(len));
        } else {
            text.extend_from_slice(pieces[noise.below(pieces.len())].as_ref());
        }
    }
    text
}

#[cfg(test)]
mod tests {
    use super::run_seed;

    #[test]
    fn an_unset_or_invalid_seed_keeps_the_fixed_seeds() {
        for text in [
            None,
            Some(""),
            Some("x"),
            Some("-1"),
            Some("18446744073709551616"),
        ] {
            assert_eq!(run_seed(text), 0, "{text:?}");
        }
    }

    #[test]
    fn a_whole_number_is_the_seed_with_spaces_ignored() {
        assert_eq!(run_seed(Some("7")), 7);
        assert_eq!(run_seed(Some(" 7 ")), 7);
    }
}

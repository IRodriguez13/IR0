// SPDX-License-Identifier: GPL-3.0-only
//! The headers of a 32-bit ELF file as those of a 64-bit one, so the loader
//! (fs/binfmt_elf.c) has one form of them (Linux compiles the loader twice,
//! fs/compat_binfmt_elf.c). Every value is zero-extended: what the loader
//! checks later cannot have wrapped here.

use crate::errno::{Result, EINVAL, ENOEXEC};

/// Elf32_Ehdr and Elf32_Phdr.
const EHDR32: usize = 52;
const PHDR32: usize = 32;
/// Elf64_Ehdr and Elf64_Phdr.
const EHDR64: usize = 64;
const PHDR64: usize = 56;

/// e_ident, e_type, e_machine and e_version are the same in both.
const EHDR_COMMON: usize = 24;
const E_PHENTSIZE32: usize = 42;
const E_PHENTSIZE64: usize = 54;

/// Fields of one header, in order, to fields of the other.
struct Fields<'a> {
    from: &'a [u8],
    to: &'a mut [u8],
}

impl Fields<'_> {
    /// `n` bytes as they are.
    fn same(&mut self, n: usize) -> Result {
        self.widen(n, n)
    }

    /// An address, an offset or a size.
    fn word(&mut self) -> Result {
        self.widen(4, 8)
    }

    fn widen(&mut self, from: usize, to: usize) -> Result {
        let (value, rest) = self.from.split_at_checked(from).ok_or(EINVAL)?;
        self.from = rest;
        let (field, rest) = core::mem::take(&mut self.to).split_at_mut_checked(to).ok_or(EINVAL)?;
        self.to = rest;
        field.fill(0);
        field.get_mut(..from).ok_or(EINVAL)?.copy_from_slice(value);
        Ok(())
    }
}

fn widen_ehdr(from: &[u8], to: &mut [u8]) -> Result {
    let entry = from.get(E_PHENTSIZE32..E_PHENTSIZE32 + 2).ok_or(EINVAL)?;
    if entry != (PHDR32 as u16).to_le_bytes() {
        return Err(ENOEXEC);
    }
    let mut fields = Fields { from, to: &mut *to };
    fields.same(EHDR_COMMON)?;
    for _ in 0..3 {
        fields.word()?; // e_entry, e_phoff, e_shoff
    }
    fields.same(16)?; // e_flags and the six halves
    to.get_mut(E_PHENTSIZE64..E_PHENTSIZE64 + 2)
        .ok_or(EINVAL)?
        .copy_from_slice(&(PHDR64 as u16).to_le_bytes());
    Ok(())
}

fn widen_phdr(from: &[u8], to: &mut [u8]) -> Result {
    // p_flags is second in 64 bits, for its alignment, and seventh in 32.
    let (head, tail) = (from.get(..24).ok_or(EINVAL)?, from.get(24..PHDR32).ok_or(EINVAL)?);
    let (p_type, words) = head.split_at(4);
    let (p_flags, p_align) = tail.split_at(4);
    Fields { from: p_type, to: to.get_mut(..4).ok_or(EINVAL)? }.same(4)?;
    Fields { from: p_flags, to: to.get_mut(4..8).ok_or(EINVAL)? }.same(4)?;
    let mut fields = Fields { from: words, to: to.get_mut(8..48).ok_or(EINVAL)? };
    for _ in 0..5 {
        fields.word()?; // p_offset, p_vaddr, p_paddr, p_filesz, p_memsz
    }
    Fields { from: p_align, to: to.get_mut(48..PHDR64).ok_or(EINVAL)? }.word()
}

c_exchange! {
    /// The Elf32_Ehdr at the start of `input` as an Elf64_Ehdr. ENOEXEC when
    /// its program headers are not Elf32_Phdr.
    fn elf32_widen_ehdr(input, output) {
        let from = input.get(..EHDR32).ok_or(ENOEXEC)?;
        widen_ehdr(from, output.get_mut(..EHDR64).ok_or(EINVAL)?)?;
        Ok(EHDR64)
    }

    /// All the Elf32_Phdr of `input` as Elf64_Phdr.
    fn elf32_widen_phdrs(input, output) {
        let count = input.len() / PHDR32;
        if output.len() < count * PHDR64 {
            return Err(EINVAL);
        }
        for (from, to) in input.chunks_exact(PHDR32).zip(output.chunks_exact_mut(PHDR64)) {
            widen_phdr(from, to)?;
        }
        Ok(count * PHDR64)
    }
}

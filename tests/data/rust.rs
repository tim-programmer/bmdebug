// Source of rust.elf, for testing how Rust types are read. It uses no core library, so that it
// builds with the host compiler alone (rustc 1.72.1):
//   RUSTC_BOOTSTRAP=1 rustc --edition 2021 -g -C panic=abort --target thumbv7em-none-eabihf \
//     --remap-path-prefix $PWD=. --emit obj -o rust.o rust.rs
//   arm-none-eabi-ld --unresolved-symbols=ignore-all -Ttext=0x10000 -Tdata=0x20000000 -e 0 rust.o -o rust.elf
#![feature(arbitrary_self_types, no_core, lang_items, rustc_attrs, intrinsics)]
#![no_core]
#![no_std]
#![crate_type="lib"]
#[lang="sized"] trait Sized {}
#[lang="copy"] trait Copy {}
#[lang="sync"] trait Sync {}
#[lang="freeze"] trait Freeze {}
#[lang="destruct"] trait Destruct {}
#[lang="drop"] trait Drop { fn drop(&mut self); }
#[lang="drop_in_place"] unsafe fn dip<T: ?Sized>(_: *mut T) {}
#[lang="structural_peq"] trait SP {}
#[lang="structural_teq"] trait ST {}

#[lang="receiver"] trait Rc {} impl<T: ?Sized> Rc for &T {}
#[lang="eq"] trait PartialEq<R: ?Sized = Self> { fn eq(&self, o: &R) -> bool; }
impl Copy for u32 {} impl Copy for f32 {} impl Sync for Motor {} impl Sync for u32 {} impl Sync for Option<u32> {} impl Sync for State {} impl Sync for (u8,i16) {} impl Sync for Mode {} impl Sync for u64 {} impl Sync for bool {}
impl Sync for [f32; 4] {}
#[repr(C)] pub struct Gains { kp: f32, ki: f32 }
pub struct Motor { speed: i32, gains: Gains, on: bool, axis: [i16; 3] }
pub enum Option<T> { None, Some(T) }
pub enum State { Idle, Running { rpm: u32, load: f32 }, Fault(u8) }
pub enum Mode { Off, Slow, Fast }
pub mod drive {
  #[used] pub static mut MOTOR: super::Motor = super::Motor { speed: 5, gains: super::Gains { kp: 1.5, ki: 0.5 }, on: true, axis: [1,2,3] };
}
#[used] pub static mut TARGET: Option<u32> = Option::Some(7);
#[used] pub static mut STATE: State = State::Running { rpm: 3000, load: 0.5 };
#[used] pub static mut MODE: Mode = Mode::Fast;
#[used] pub static mut PAIR: (u8, i16) = (1, 3);
#[used] pub static mut BIG: u64 = 1;
#[used] pub static mut ARR: [f32; 4] = [1.0; 4];

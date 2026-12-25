//! A small writer of AS3 bytecode (ABC, as a `DoABC` tag of a UI movie
//! carries it): enough to define classes with slots, methods and
//! constructors, whose code the caller assembles with [`Code`].
//!
//! Every name is a QName in a package namespace; methods take untyped
//! parameters and return untyped values. Scope depths follow the way the
//! title's own movies have their classes compiled: a class whose ancestry
//! (outermost first, its own base last) is `k` classes long has its class
//! initialiser start at depth `k + 2` and its constructor and methods at
//! `k + 3`, each pushing one scope; the script that defines it starts at 1
//! and pushes the global object and each ancestor.
//!
//! The pools and the file are C++, in `cpp/abc.cpp`; this is their Rust face.

use std::ptr::NonNull;

use crate::ffi;

/// An ABC variable-length unsigned integer.
pub fn put_u30(out: &mut Vec<u8>, value: u32) {
    let mut bytes = [0; 5];
    // SAFETY: a u32 takes at most five bytes of seven bits.
    let len = unsafe { ffi::larp_abc_put_u30(value, bytes.as_mut_ptr()) };
    out.extend(&bytes[..len]);
}

/// A method body's instructions.
#[derive(Default)]
pub struct Code(pub Vec<u8>);

/// The instructions [`Code`] writes, by their AVM2 opcode.
impl Code {
    #[must_use]
    pub fn new() -> Self {
        Self::default()
    }

    fn op(mut self, opcode: u8) -> Self {
        self.0.push(opcode);
        self
    }

    fn op_u30(self, opcode: u8, value: u32) -> Self {
        let mut code = self.op(opcode);
        put_u30(&mut code.0, value);
        code
    }

    fn op_u30_u30(self, opcode: u8, first: u32, second: u32) -> Self {
        let mut code = self.op_u30(opcode, first);
        put_u30(&mut code.0, second);
        code
    }

    #[must_use]
    pub fn getlocal(self, index: u8) -> Self {
        match index {
            0..=3 => self.op(0xD0 + index),
            _ => self.op_u30(0x62, u32::from(index)),
        }
    }
    #[must_use]
    pub fn setlocal(self, index: u8) -> Self {
        match index {
            0..=3 => self.op(0xD4 + index),
            _ => self.op_u30(0x63, u32::from(index)),
        }
    }
    #[must_use]
    pub fn pushscope(self) -> Self {
        self.op(0x30)
    }
    #[must_use]
    pub fn popscope(self) -> Self {
        self.op(0x1D)
    }
    #[must_use]
    pub fn pushnull(self) -> Self {
        self.op(0x20)
    }
    #[must_use]
    pub fn pushtrue(self) -> Self {
        self.op(0x26)
    }
    #[must_use]
    pub fn pushfalse(self) -> Self {
        self.op(0x27)
    }
    #[must_use]
    pub fn pushbyte(mut self, value: u8) -> Self {
        self.0.extend([0x24, value]);
        self
    }
    /// `string` is a string pool index ([`Abc::string`]).
    #[must_use]
    pub fn pushstring(self, string: u32) -> Self {
        self.op_u30(0x2C, string)
    }
    #[must_use]
    pub fn not(self) -> Self {
        self.op(0x96)
    }
    #[must_use]
    pub fn bitand(self) -> Self {
        self.op(0xA8)
    }
    #[must_use]
    pub fn convert_b(self) -> Self {
        self.op(0x76)
    }
    #[must_use]
    pub fn strictequals(self) -> Self {
        self.op(0xAC)
    }
    #[must_use]
    pub fn returnvoid(self) -> Self {
        self.op(0x47)
    }
    #[must_use]
    pub fn constructsuper(self, arguments: u32) -> Self {
        self.op_u30(0x49, arguments)
    }
    #[must_use]
    pub fn construct(self, arguments: u32) -> Self {
        self.op_u30(0x42, arguments)
    }
    /// The multinames are pool indices ([`Abc::qname`]) from here on.
    #[must_use]
    pub fn getlex(self, name: u32) -> Self {
        self.op_u30(0x60, name)
    }
    #[must_use]
    pub fn findpropstrict(self, name: u32) -> Self {
        self.op_u30(0x5D, name)
    }
    #[must_use]
    pub fn getproperty(self, name: u32) -> Self {
        self.op_u30(0x66, name)
    }
    #[must_use]
    pub fn setproperty(self, name: u32) -> Self {
        self.op_u30(0x61, name)
    }
    #[must_use]
    pub fn initproperty(self, name: u32) -> Self {
        self.op_u30(0x68, name)
    }
    #[must_use]
    pub fn callproperty(self, name: u32, arguments: u32) -> Self {
        self.op_u30_u30(0x46, name, arguments)
    }
    #[must_use]
    pub fn callpropvoid(self, name: u32, arguments: u32) -> Self {
        self.op_u30_u30(0x4F, name, arguments)
    }
    #[must_use]
    pub fn newclass(self, class: u32) -> Self {
        self.op_u30(0x58, class)
    }
}

/// A constructor or method for [`Abc::class`]: how many parameters it
/// takes, the most values it stacks, how many locals it uses (`this`, the
/// parameters and any more), and its code.
pub struct Body {
    pub parameters: u32,
    pub max_stack: u32,
    pub locals: u32,
    pub code: Code,
}

impl Body {
    /// Borrows the code: only good while `self` is.
    fn to_ffi(&self) -> ffi::AbcBody {
        ffi::AbcBody {
            parameters: self.parameters,
            max_stack: self.max_stack,
            locals: self.locals,
            code: self.code.0.as_ptr(),
            code_len: self.code.0.len(),
        }
    }
}

/// An ABC file being made.
pub struct Abc(NonNull<ffi::Opaque>);

// SAFETY: this alone owns the C++ file, which has no tie to a thread.
unsafe impl Send for Abc {}
// SAFETY: nothing works on a shared one.
unsafe impl Sync for Abc {}

impl Default for Abc {
    fn default() -> Self {
        // SAFETY: a plain call; never null (it aborts without memory).
        Self(NonNull::new(unsafe { ffi::larp_abc_new() }).expect("an ABC file"))
    }
}

impl Drop for Abc {
    fn drop(&mut self) {
        // SAFETY: the file this owns.
        unsafe { ffi::larp_abc_free(self.0.as_ptr()) };
    }
}

// SAFETY of the calls: a live file, and slices with their lengths, which the
// C++ code copies from.
impl Abc {
    #[must_use]
    pub fn new() -> Self {
        Self::default()
    }

    /// The string pool index of `text`.
    pub fn string(&mut self, text: &[u8]) -> u32 {
        // SAFETY: see the impl.
        unsafe { ffi::larp_abc_string(self.0.as_ptr(), text.as_ptr(), text.len()) }
    }

    /// The multiname index of `name` in the package namespace `package`
    /// (`b""` for the public one).
    pub fn qname(&mut self, package: &[u8], name: &[u8]) -> u32 {
        let abc = self.0.as_ptr();
        // SAFETY: see the impl.
        unsafe {
            ffi::larp_abc_qname(
                abc,
                package.as_ptr(),
                package.len(),
                name.as_ptr(),
                name.len(),
            )
        }
    }

    /// The multiname index of a full class name `package.Name`; `None`
    /// when it has no package.
    pub fn class_name(&mut self, full: &[u8]) -> Option<u32> {
        // SAFETY: see the impl.
        let name = unsafe { ffi::larp_abc_class_name(self.0.as_ptr(), full.as_ptr(), full.len()) };
        (name != 0).then_some(name)
    }

    /// Defines the class `name` (a multiname) extending `ancestry`'s last
    /// class, with `ancestry` its whole ancestry, outermost first (each a
    /// multiname, as the script pushes them on the scope chain). `slots`
    /// are untyped instance slots; `methods` are instance methods, by name.
    /// The class initialiser does nothing.
    pub fn class(
        &mut self,
        name: u32,
        ancestry: &[u32],
        constructor: Body,
        slots: &[u32],
        methods: Vec<(u32, Body)>,
    ) -> Option<()> {
        let of: Vec<ffi::AbcMethod> = methods
            .iter()
            .map(|(name, body)| ffi::AbcMethod {
                name: *name,
                body: body.to_ffi(),
            })
            .collect();
        // SAFETY: see the impl; `constructor` and `methods` hold the code.
        let made = unsafe {
            ffi::larp_abc_class(
                self.0.as_ptr(),
                name,
                ancestry.as_ptr(),
                ancestry.len(),
                &constructor.to_ffi(),
                slots.as_ptr(),
                slots.len(),
                of.as_ptr(),
                of.len(),
            )
        };
        (made != 0).then_some(())
    }

    /// The `DoABC` tag body (lazily initialised, unnamed): one script per
    /// class, each defining its class in slot 1 of its global object.
    #[must_use]
    pub fn do_abc(self) -> Option<Vec<u8>> {
        let mut out = ffi::Buf::empty();
        // SAFETY: see the impl; the buffer holds bytes.
        unsafe {
            ffi::larp_abc_write(self.0.as_ptr(), &mut out);
            Some(out.to_vec())
        }
    }
}

/// The ancestry of a Flex `SpriteAsset`, outermost first: (package, name).
pub const SPRITE_ASSET_ANCESTRY: [(&str, &str); 7] = [
    ("", "Object"),
    ("flash.events", "EventDispatcher"),
    ("flash.display", "DisplayObject"),
    ("flash.display", "InteractiveObject"),
    ("flash.display", "DisplayObjectContainer"),
    ("flash.display", "Sprite"),
    ("mx.core", "SpriteAsset"),
];

impl Abc {
    /// The multinames of `ancestry`'s classes.
    pub fn ancestry(&mut self, ancestry: &[(&str, &str)]) -> Vec<u32> {
        ancestry
            .iter()
            .map(|(package, name)| self.qname(package.as_bytes(), name.as_bytes()))
            .collect()
    }

    /// Defines `full` (`package.Name`) as an empty sealed subclass of
    /// `mx.core.SpriteAsset`, the way the title's icon movie defines its
    /// own sprite classes: the same code, scope depths and stack sizes. The
    /// superclass is looked up when the class is first used, so the movie
    /// must define `mx.core.SpriteAsset` itself.
    pub fn sprite_asset(&mut self, full: &[u8]) -> Option<u32> {
        let ancestry = self.ancestry(&SPRITE_ASSET_ANCESTRY);
        let name = self.class_name(full)?;
        let constructor = Body {
            parameters: 0,
            max_stack: 1,
            locals: 1,
            code: Code::new()
                .getlocal(0)
                .pushscope()
                .getlocal(0)
                .constructsuper(0)
                .returnvoid(),
        };
        self.class(name, &ancestry, constructor, &[], Vec::new())?;
        Some(name)
    }
}

#[cfg(test)]
mod tests {
    use super::{Abc, Body, Code, put_u30};

    #[test]
    fn u30_takes_seven_bits_a_byte_low_first() {
        let mut out = Vec::new();
        for value in [0, 0x7F, 0x80, 0x3FFF, 0x4000] {
            put_u30(&mut out, value);
        }
        assert_eq!(out, [0x00, 0x7F, 0x80, 0x01, 0xFF, 0x7F, 0x80, 0x80, 0x01]);
    }

    #[test]
    fn a_sprite_asset_class_is_compiled_as_the_titles_own_are() {
        let mut abc = Abc::new();
        abc.sprite_asset(b"platform_keys.input_icons.Main_Button_33")
            .unwrap();
        let body = abc.do_abc().unwrap();
        // Lazily initialised, unnamed, then version 46.16.
        assert_eq!(&body[..9], &[1, 0, 0, 0, 0, 16, 0, 46, 0]);
        let at = |code: &[u8]| body.windows(code.len()).position(|window| window == code);
        // The class initialiser and constructor bodies, with their stack,
        // locals and scope depths as the title's icon movie has them.
        assert!(at(&[1, 1, 9, 10, 3, 0xD0, 0x30, 0x47]).is_some());
        assert!(at(&[1, 1, 10, 11, 6, 0xD0, 0x30, 0xD0, 0x49, 0x00, 0x47]).is_some());
        // The script: depth 1 to 9, the seven ancestors pushed and popped.
        let script = at(&[2, 1, 1, 9]).unwrap();
        let code = &body[script + 5..];
        assert_eq!(code.iter().filter(|&&op| op == 0x30).count() >= 8, true);
        assert!(at(&[0x1D; 7]).is_some());
    }

    #[test]
    fn code_takes_the_short_form_of_a_local_and_u30_operands() {
        let code = Code::new()
            .getlocal(3)
            .getlocal(4)
            .setlocal(1)
            .setlocal(200)
            .pushbyte(0xFF)
            .callproperty(0x80, 2);

        assert_eq!(
            code.0,
            [
                0xD3, 0x62, 0x04, 0xD5, 0x63, 0xC8, 0x01, 0x24, 0xFF, 0x46, 0x80, 0x01, 0x02
            ]
        );
    }

    #[test]
    fn a_name_is_pooled_once_and_a_class_name_splits_at_its_last_dot() {
        let mut abc = Abc::new();

        let name = abc.qname(b"a.b", b"C");

        assert_eq!(abc.string(b"a.b"), 1);
        assert_eq!(abc.string(b"C"), 2);
        assert_eq!(abc.class_name(b"a.b.C"), Some(name));
        assert_eq!(abc.qname(b"a.b", b"D"), name + 1);
        assert_eq!(abc.class_name(b"C"), None);
        // No ancestry, no base to extend.
        let body = || Body {
            parameters: 0,
            max_stack: 0,
            locals: 1,
            code: Code::new().returnvoid(),
        };
        assert_eq!(abc.class(name, &[], body(), &[], Vec::new()), None);
        assert_eq!(
            abc.class(name, &[name + 1], body(), &[], Vec::new()),
            Some(())
        );
    }

    #[test]
    fn a_class_with_a_slot_and_a_method_is_written_whole() {
        let mut abc = Abc::new();
        let name = abc.qname(b"p", b"C");
        let base = abc.qname(b"", b"Object");
        let slot = abc.qname(b"", b"s");
        let method = abc.qname(b"", b"m");
        let body = |parameters, max_stack, locals| Body {
            parameters,
            max_stack,
            locals,
            code: Code::new().returnvoid(),
        };
        let methods = vec![(method, body(2, 1, 3))];
        abc.class(name, &[base], body(1, 2, 2), &[slot], methods)
            .unwrap();

        let written = abc.do_abc().unwrap();

        let expected: [&[u8]; 14] = [
            // Lazily initialised, unnamed; version 46.16; no numbers.
            &[1, 0, 0, 0, 0, 16, 0, 46, 0, 0, 0, 0],
            // Strings 1 to 6, the public package's empty one third.
            b"\x07\x01p\x01C\x00\x06Object\x01s\x01m",
            // The package namespaces `p` and public, no namespace sets, then
            // the QNames p.C, Object, s and m.
            &[3, 0x16, 1, 0x16, 3, 0],
            &[5, 7, 1, 2, 7, 2, 4, 7, 2, 5, 7, 2, 6],
            // The class initialiser, the constructor of one parameter, the
            // method of two, the script; no metadata.
            &[4, 0, 0, 0, 0, 1, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0],
            &[0, 0, 0, 0, 0],
            // The sealed class C of Object, built by method 1, with the slot
            // s and the method m as method 2; its initialiser is method 0.
            &[1, 1, 2, 0x01, 0, 1, 2, 3, 0, 0, 0, 0, 4, 1, 0, 2, 0, 0],
            // The script, method 3, with class 0 as C in slot 1.
            &[1, 3, 1, 1, 4, 1, 0],
            // The bodies: stack, locals, the scope depths, the code.
            &[4, 0, 1, 1, 3, 4, 3, 0xD0, 0x30, 0x47, 0, 0],
            &[1, 2, 2, 4, 5, 1, 0x47, 0, 0],
            &[2, 1, 3, 4, 5, 1, 0x47, 0, 0],
            &[3, 2, 1, 1, 3, 15],
            &[0xD0, 0x30, 0x5D, 1, 0x60, 2, 0x30, 0x60, 2],
            &[0x58, 0, 0x1D, 0x68, 1, 0x47, 0, 0],
        ];
        assert_eq!(written, expected.concat());
    }
}

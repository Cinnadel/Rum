//! Scaleform GFx movies: the `GFX` container around a SWF tag stream.
//!
//! Reads an uncompressed movie's shapes, sprites, placements and class
//! names, writes solid vector shapes, and builds a copy of a movie with some
//! of its shapes replaced. It does not read compressed (`CFX`) movies, and it
//! does not interpret scripts, fonts, bitmaps or placement matrices.
//!
//! The code is C++, in `cpp/gfx.cpp`; this is its Rust face.

use std::collections::HashMap;
use std::ptr::NonNull;

use crate::ffi;

/// The bytes of a movie's header: `GFX`, a version and the movie's length.
pub const HEADER_BYTES: usize = 8;
/// A position in twips (a twentieth of a pixel), y down.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Point {
    pub x: i32,
    pub y: i32,
}

/// One edge of a contour, from where the previous one ended, in points of
/// some kind `P` (twips for a shape).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Edge<P = Point> {
    Line(P),
    /// A quadratic curve.
    Curve {
        control: P,
        to: P,
    },
}

impl<P: Copy> Edge<P> {
    /// The edge's control and end; a line's control is its end.
    pub fn points(self) -> [P; 2] {
        match self {
            Self::Line(to) => [to, to],
            Self::Curve { control, to } => [control, to],
        }
    }

    /// The same edge with every point moved by `place`.
    pub fn map<Q>(self, place: impl Fn(P) -> Q) -> Edge<Q> {
        match self {
            Self::Line(to) => Edge::Line(place(to)),
            Self::Curve { control, to } => Edge::Curve {
                control: place(control),
                to: place(to),
            },
        }
    }
}

/// One closed outline, in points of some kind `P` (twips for a shape).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Contour<P = Point> {
    pub start: P,
    pub edges: Vec<Edge<P>>,
}

impl<P: Copy> Contour<P> {
    /// Its start, then each edge's control and end.
    pub fn points(&self) -> impl Iterator<Item = P> + '_ {
        std::iter::once(self.start).chain(self.edges.iter().flat_map(|edge| edge.points()))
    }

    /// The same outline with every point moved by `place`.
    pub fn map<Q>(&self, place: impl Fn(P) -> Q) -> Contour<Q> {
        Contour {
            start: place(self.start),
            edges: self.edges.iter().map(|edge| edge.map(&place)).collect(),
        }
    }
}

/// The body of a `DefineShape3` tag, made by [`shape`]. It carries the id
/// of the shape it defines.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ShapeBody {
    id: u16,
    bytes: Vec<u8>,
}

/// What one placement tag does at its depth.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Change {
    /// A character placed at a free depth.
    Place(u16),
    /// A character placed at a free depth as a mask over deeper ones.
    Mask(u16),
    /// The character at the depth replaced by this one.
    Replace(u16),
    /// The character at the depth moved or recoloured.
    Modify,
    /// The character at the depth removed.
    Remove,
    /// A placement this module does not read (`PlaceObject3`).
    Unread,
}

/// A depth of a timeline: deeper characters are drawn first.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct Depth(pub u16);

/// One placement tag of a timeline.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Placement {
    /// The frame it is in, counted from 0.
    pub frame: u16,
    pub depth: Depth,
    pub change: Change,
}

/// A sprite and its own timeline.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Sprite {
    pub id: u16,
    pub placements: Vec<Placement>,
}

impl Point {
    fn to_ffi(self) -> ffi::Point {
        ffi::Point {
            x: self.x,
            y: self.y,
        }
    }

    fn from_ffi(p: ffi::Point) -> Self {
        Self { x: p.x, y: p.y }
    }
}

impl Placement {
    fn from_ffi(p: &ffi::Placement) -> Self {
        Self {
            frame: p.frame,
            depth: Depth(p.depth),
            change: match p.change {
                0 => Change::Place(p.character),
                1 => Change::Mask(p.character),
                2 => Change::Replace(p.character),
                3 => Change::Modify,
                4 => Change::Remove,
                _ => Change::Unread,
            },
        }
    }
}

/// What a call that fills a buffer of `T`s gave, if it succeeded.
///
/// # Safety
/// `call` must leave the buffer empty or full of `T`s.
unsafe fn filled<T: Copy>(call: impl FnOnce(*mut ffi::Buf) -> u32) -> Option<Vec<T>> {
    let mut out = ffi::Buf::empty();
    // SAFETY: the caller's.
    (call(&mut out) != 0).then(|| unsafe { out.to_vec() })
}

/// Whether `header` starts an uncompressed movie `len` bytes long.
#[must_use]
pub fn names_movie(header: &[u8; HEADER_BYTES], len: usize) -> bool {
    // SAFETY: the C++ code reads the header's eight bytes.
    unsafe { ffi::larp_gfx_names_movie(header.as_ptr(), len) != 0 }
}

/// An uncompressed movie with its top-level tags listed.
pub struct Movie<'a> {
    /// The C++ movie, which keeps a pointer to `bytes`.
    movie: NonNull<ffi::Opaque>,
    bytes: &'a [u8],
    /// How many `DefineShape3` tags define each shape id.
    shape_counts: HashMap<u16, usize>,
}

// SAFETY: this alone owns the C++ movie, which has no tie to a thread.
unsafe impl Send for Movie<'_> {}
// SAFETY: the C++ movie never changes once parsed.
unsafe impl Sync for Movie<'_> {}

impl Drop for Movie<'_> {
    fn drop(&mut self) {
        // SAFETY: the movie this owns.
        unsafe { ffi::larp_gfx_free(self.movie.as_ptr()) };
    }
}

// SAFETY of the calls: a live movie, whose bytes `'a` keeps, and slices with
// their lengths. Each buffer holds what `larp_gfx_*` says it does.
impl<'a> Movie<'a> {
    /// Lists the tags of `bytes`. `None` when they are not an uncompressed
    /// movie, the length in the header is not theirs, or a tag runs past
    /// the end.
    #[must_use]
    pub fn parse(bytes: &'a [u8]) -> Option<Self> {
        // SAFETY: see the impl.
        let movie = NonNull::new(unsafe { ffi::larp_gfx_parse(bytes.as_ptr(), bytes.len()) })?;
        let mut counts = ffi::Buf::empty();
        // SAFETY: see the impl.
        let counts: Vec<ffi::ShapeCount> = unsafe {
            ffi::larp_gfx_shape_counts(movie.as_ptr(), &mut counts);
            counts.to_vec()
        };
        let shape_counts = counts
            .iter()
            .map(|c| (c.id as u16, c.count as usize))
            .collect();
        Some(Self {
            movie,
            bytes,
            shape_counts,
        })
    }

    /// How many `DefineShape3` tags define each shape id.
    #[must_use]
    pub fn shape_counts(&self) -> &HashMap<u16, usize> {
        &self.shape_counts
    }

    /// The bounds and the first fill of the shape `id`, when one
    /// `DefineShape3` defines it and its fields can be read.
    #[must_use]
    pub fn shape_look(&self, id: u16) -> Option<ShapeLook> {
        let none = ffi::Point { x: 0, y: 0 };
        let mut look = ffi::Look {
            low: none,
            high: none,
            solid: 0,
            rgba: [0; 4],
        };
        // SAFETY: see the impl.
        let read = unsafe { ffi::larp_gfx_shape_look(self.movie.as_ptr(), id.into(), &mut look) };
        (read != 0).then_some(ShapeLook {
            low: Point::from_ffi(look.low),
            high: Point::from_ffi(look.high),
            rgba: (look.solid != 0).then_some(look.rgba),
        })
    }

    /// Whether the movie defines buttons, whose records place characters
    /// this module does not read.
    #[must_use]
    pub fn defines_buttons(&self) -> bool {
        // SAFETY: see the impl.
        unsafe { ffi::larp_gfx_defines_buttons(self.movie.as_ptr()) != 0 }
    }

    /// The placements of the movie's own timeline. `None` when one is too
    /// short for its fields.
    #[must_use]
    pub fn timeline(&self) -> Option<Vec<Placement>> {
        // SAFETY: see the impl.
        let found = unsafe {
            filled::<ffi::Placement>(|out| ffi::larp_gfx_timeline(self.movie.as_ptr(), out))
        }?;
        Some(found.iter().map(Placement::from_ffi).collect())
    }

    /// The movie's sprites: an id, a frame count, then tags of their own.
    /// `None` when a sprite's tags run past its body or a placement is too
    /// short.
    #[must_use]
    pub fn sprites(&self) -> Option<Vec<Sprite>> {
        let mut placements = ffi::Buf::empty();
        // SAFETY: see the impl.
        let (sprites, placements) = unsafe {
            let sprites = filled::<ffi::Sprite>(|out| {
                ffi::larp_gfx_sprites(self.movie.as_ptr(), out, &mut placements)
            })?;
            (sprites, placements.to_vec::<ffi::Placement>())
        };
        // Every sprite's placements, one sprite after the other.
        let mut rest = placements.iter();
        let sprites = sprites.iter().map(|s| Sprite {
            id: s.id as u16,
            placements: rest
                .by_ref()
                .take(s.placements as usize)
                .map(Placement::from_ffi)
                .collect(),
        });
        Some(sprites.collect())
    }

    /// Class names from SymbolClass, without their NUL terminators.
    /// Import and export names are not classes. A truncated table returns None.
    #[must_use]
    pub fn classes(&self) -> Option<Vec<(u16, &'a [u8])>> {
        // SAFETY: see the impl.
        let found =
            unsafe { filled::<ffi::Class>(|out| ffi::larp_gfx_classes(self.movie.as_ptr(), out)) }?;
        let bytes = self.bytes;
        Some(
            found
                .iter()
                .map(|c| (c.id as u16, &bytes[c.at..][..c.len]))
                .collect(),
        )
    }

    /// A copy of the movie in which each body replaces the shape it names,
    /// and every other tag is as it was. `None` when two bodies name one
    /// shape, or a body names no `DefineShape3` or more than one.
    #[must_use]
    pub fn replace_shapes(&self, bodies: &[ShapeBody]) -> Option<Vec<u8>> {
        let of: Vec<ffi::ShapeBody> = bodies
            .iter()
            .map(|b| ffi::ShapeBody {
                bytes: b.bytes.as_ptr(),
                len: b.bytes.len(),
                id: b.id.into(),
            })
            .collect();
        let movie = self.movie.as_ptr();
        // SAFETY: see the impl.
        unsafe { filled(|out| ffi::larp_gfx_replace_shapes(movie, of.as_ptr(), of.len(), out)) }
    }

    /// A copy of the movie that also defines a copy of each sprite of
    /// `copies` (and of the shapes it places) under new character ids,
    /// exported under its class name, with `abc` (a `DoABC` body, as
    /// [`crate::abc::Abc`] makes) defining those classes. The new tags
    /// go before the first `ShowFrame` (or the end, in a movie without
    /// one); every other tag is as it was. `None`
    /// when a sprite is not one `DefineSprite` of its movie, places anything
    /// but shapes each defined once there, uses `PlaceObject3`, or the ids
    /// run out.
    #[must_use]
    pub fn with_sprite_copies(&self, copies: &[SpriteCopy], abc: &[u8]) -> Option<Vec<u8>> {
        let of: Vec<ffi::SpriteCopy> = copies
            .iter()
            .map(|c| ffi::SpriteCopy {
                from: c.from.movie.as_ptr(),
                name: c.class.as_ptr(),
                name_len: c.class.len(),
                sprite: c.sprite.into(),
            })
            .collect();
        let movie = self.movie.as_ptr();
        // SAFETY: see the impl.
        unsafe {
            filled(|out| {
                ffi::larp_gfx_with_sprite_copies(
                    movie,
                    of.as_ptr(),
                    of.len(),
                    abc.as_ptr(),
                    abc.len(),
                    out,
                )
            })
        }
    }
}

/// A sprite of a movie, to copy into another one under a class name
/// ([`Movie::with_sprite_copies`]).
pub struct SpriteCopy<'m, 'a> {
    pub from: &'m Movie<'a>,
    pub sprite: u16,
    /// The full class name, package and all, without a NUL.
    pub class: Vec<u8>,
}

/// A defined shape seen from outside: its bounds in twips, and the colour
/// of its first fill style when that fill is solid.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ShapeLook {
    /// The left and top edges.
    pub low: Point,
    /// The right and bottom edges.
    pub high: Point,
    pub rgba: Option<[u8; 4]>,
}

/// A `DefineShape3` body: `contours` filled with one solid colour, holes
/// running the other way to the outer contours. Every edge carries the
/// colour as fill style 0. `None` when a contour does not end where it
/// starts, or a coordinate does not fit the record's fields.
#[must_use]
pub fn shape(id: u16, rgba: [u8; 4], contours: &[Contour]) -> Option<ShapeBody> {
    let edges: Vec<Vec<ffi::Edge>> = contours
        .iter()
        .map(|c| {
            let edges = c.edges.iter().map(|edge| {
                let [control, to] = edge.points().map(Point::to_ffi);
                ffi::Edge {
                    curve: matches!(edge, Edge::Curve { .. }).into(),
                    control,
                    to,
                }
            });
            edges.collect()
        })
        .collect();
    let of: Vec<ffi::Contour> = contours
        .iter()
        .zip(&edges)
        .map(|(c, edges)| ffi::Contour {
            start: c.start.to_ffi(),
            edges: edges.as_ptr(),
            count: edges.len(),
        })
        .collect();
    // SAFETY: `edges` keeps every contour's edges; the buffer holds bytes.
    let bytes = unsafe {
        filled(|out| ffi::larp_gfx_shape(id.into(), rgba.as_ptr(), of.as_ptr(), of.len(), out))
    }?;
    Some(ShapeBody { id, bytes })
}

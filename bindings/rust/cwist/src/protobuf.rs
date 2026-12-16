//! Protocol Buffers wire-format helpers: a writer that builds a serialized
//! message and a reader that walks the fields of one. They carry gRPC
//! payloads; there is no schema layer.

use crate::support::rc;
use crate::Error;
use cwist_sys as sys;
use std::ffi::CStr;
use std::marker::PhantomData;

/// Largest valid field number (2^29 - 1).
pub const MAX_FIELD_NUMBER: u32 = sys::CWIST_PB_MAX_FIELD_NUMBER;

/// The wire type of a field key.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum WireType {
    /// Variable-length integer.
    Varint,
    /// Eight little-endian bytes.
    Fixed64,
    /// Length-delimited bytes (strings, bytes, nested messages).
    Len,
    /// Four little-endian bytes.
    Fixed32,
}

impl WireType {
    fn to_sys(self) -> sys::cwist_pb_wire_type_t {
        match self {
            WireType::Varint => sys::CWIST_PB_VARINT,
            WireType::Fixed64 => sys::CWIST_PB_64BIT,
            WireType::Len => sys::CWIST_PB_LEN,
            WireType::Fixed32 => sys::CWIST_PB_32BIT,
        }
    }
}

/// Builds one serialized message. The buffer is CWIST memory, released on
/// drop. `Send`, not `Sync`.
pub struct Writer {
    raw: sys::cwist_pb_writer,
}

// SAFETY: the writer owns a plain heap buffer with no thread affinity.
unsafe impl Send for Writer {}

impl Writer {
    /// An empty writer.
    pub fn new() -> Writer {
        // SAFETY: an all-zero writer is what cwist_pb_writer_init produces;
        // init is still called so the C side defines the starting state.
        let mut raw: sys::cwist_pb_writer = unsafe { std::mem::zeroed() };
        // SAFETY: raw is writable.
        unsafe { sys::cwist_pb_writer_init(&mut raw) };
        Writer { raw }
    }

    /// The bytes written so far.
    pub fn as_bytes(&self) -> &[u8] {
        // SAFETY: data/len describe the writer's buffer, which changes only
        // through `&mut self`.
        unsafe { crate::support::bytes(self.raw.data.cast(), self.raw.len) }
    }

    /// The number of bytes written so far.
    pub fn len(&self) -> usize {
        self.raw.len
    }

    /// Whether nothing has been written.
    pub fn is_empty(&self) -> bool {
        self.raw.len == 0
    }

    /// Makes room for `extra` more bytes.
    pub fn reserve(&mut self, extra: usize) -> Result<(), Error> {
        // SAFETY: the writer is live and exclusively borrowed (as in every
        // method below).
        rc(
            unsafe { sys::cwist_pb_writer_reserve(&mut self.raw, extra) },
            "cwist_pb_writer_reserve",
        )
    }

    /// Appends a bare varint (no key).
    pub fn write_varint(&mut self, value: u64) -> Result<(), Error> {
        // SAFETY: see reserve.
        rc(
            unsafe { sys::cwist_pb_write_varint(&mut self.raw, value) },
            "cwist_pb_write_varint",
        )
    }

    /// Appends a field key. Field numbers are 1 to
    /// [`MAX_FIELD_NUMBER`].
    pub fn write_key(&mut self, field: u32, wire_type: WireType) -> Result<(), Error> {
        // SAFETY: see reserve.
        rc(
            unsafe { sys::cwist_pb_write_key(&mut self.raw, field, wire_type.to_sys()) },
            "cwist_pb_write_key",
        )
    }

    /// Appends four little-endian bytes (no key).
    pub fn write_raw32(&mut self, value: u32) -> Result<(), Error> {
        // SAFETY: see reserve.
        rc(
            unsafe { sys::cwist_pb_write_raw32(&mut self.raw, value) },
            "cwist_pb_write_raw32",
        )
    }

    /// Appends eight little-endian bytes (no key).
    pub fn write_raw64(&mut self, value: u64) -> Result<(), Error> {
        // SAFETY: see reserve.
        rc(
            unsafe { sys::cwist_pb_write_raw64(&mut self.raw, value) },
            "cwist_pb_write_raw64",
        )
    }

    /// A `uint64`/`uint32` field. For `sint` fields pass
    /// [`zigzag_encode`]d values.
    pub fn write_uint64(&mut self, field: u32, value: u64) -> Result<(), Error> {
        // SAFETY: see reserve.
        rc(
            unsafe { sys::cwist_pb_write_uint64_field(&mut self.raw, field, value) },
            "cwist_pb_write_uint64_field",
        )
    }

    /// An `int64`/`int32` field.
    pub fn write_int64(&mut self, field: u32, value: i64) -> Result<(), Error> {
        // SAFETY: see reserve.
        rc(
            unsafe { sys::cwist_pb_write_int64_field(&mut self.raw, field, value) },
            "cwist_pb_write_int64_field",
        )
    }

    /// A `bool` field.
    pub fn write_bool(&mut self, field: u32, value: bool) -> Result<(), Error> {
        // SAFETY: see reserve.
        rc(
            unsafe { sys::cwist_pb_write_bool_field(&mut self.raw, field, value.into()) },
            "cwist_pb_write_bool_field",
        )
    }

    /// A `fixed32`/`sfixed32` field.
    pub fn write_fixed32(&mut self, field: u32, value: u32) -> Result<(), Error> {
        // SAFETY: see reserve.
        rc(
            unsafe { sys::cwist_pb_write_fixed32_field(&mut self.raw, field, value) },
            "cwist_pb_write_fixed32_field",
        )
    }

    /// A `fixed64`/`sfixed64` field.
    pub fn write_fixed64(&mut self, field: u32, value: u64) -> Result<(), Error> {
        // SAFETY: see reserve.
        rc(
            unsafe { sys::cwist_pb_write_fixed64_field(&mut self.raw, field, value) },
            "cwist_pb_write_fixed64_field",
        )
    }

    /// A `float` field.
    pub fn write_float(&mut self, field: u32, value: f32) -> Result<(), Error> {
        // SAFETY: see reserve.
        rc(
            unsafe { sys::cwist_pb_write_float_field(&mut self.raw, field, value) },
            "cwist_pb_write_float_field",
        )
    }

    /// A `double` field.
    pub fn write_double(&mut self, field: u32, value: f64) -> Result<(), Error> {
        // SAFETY: see reserve.
        rc(
            unsafe { sys::cwist_pb_write_double_field(&mut self.raw, field, value) },
            "cwist_pb_write_double_field",
        )
    }

    /// A `bytes` field or a nested message.
    pub fn write_bytes(&mut self, field: u32, data: &[u8]) -> Result<(), Error> {
        // SAFETY: see reserve; data is copied during the call.
        rc(
            unsafe {
                sys::cwist_pb_write_bytes_field(
                    &mut self.raw,
                    field,
                    data.as_ptr().cast(),
                    data.len(),
                )
            },
            "cwist_pb_write_bytes_field",
        )
    }

    /// A `string` field. The length travels with the string, so any UTF-8
    /// text is written unchanged.
    pub fn write_string(&mut self, field: u32, value: &str) -> Result<(), Error> {
        self.write_bytes(field, value.as_bytes())
    }

    /// A `string` field from a C string (`cwist_pb_write_string_field`).
    pub fn write_cstr(&mut self, field: u32, value: &CStr) -> Result<(), Error> {
        // SAFETY: see reserve; value is a valid C string, copied during
        // the call.
        rc(
            unsafe { sys::cwist_pb_write_string_field(&mut self.raw, field, value.as_ptr()) },
            "cwist_pb_write_string_field",
        )
    }
}

impl Default for Writer {
    fn default() -> Self {
        Writer::new()
    }
}

impl Drop for Writer {
    fn drop(&mut self) {
        // SAFETY: the buffer is CWIST memory owned by this writer; the C
        // function releases it with cwist_free.
        unsafe { sys::cwist_pb_writer_free(&mut self.raw) };
    }
}

/// The value of one decoded field, borrowed from the reader's input.
#[derive(Debug, Clone, Copy, PartialEq)]
pub enum Value<'a> {
    /// A varint; decode `sint` fields with [`zigzag_decode`].
    Varint(u64),
    /// Eight bytes, as a little-endian integer (`f64::from_bits` for
    /// `double`).
    Fixed64(u64),
    /// Length-delimited bytes.
    Bytes(&'a [u8]),
    /// Four bytes, as a little-endian integer (`f32::from_bits` for
    /// `float`).
    Fixed32(u32),
}

/// One decoded field.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Field<'a> {
    /// The field number.
    pub number: u32,
    /// The value.
    pub value: Value<'a>,
}

/// Walks the fields of a serialized message without copying it.
pub struct Reader<'a> {
    raw: sys::cwist_pb_reader,
    _data: PhantomData<&'a [u8]>,
}

impl<'a> Reader<'a> {
    /// A reader at the start of `data`.
    pub fn new(data: &'a [u8]) -> Reader<'a> {
        // SAFETY: an all-zero reader is valid; init fills it.
        let mut raw: sys::cwist_pb_reader = unsafe { std::mem::zeroed() };
        // SAFETY: data outlives the reader ('a); the reader only reads it.
        unsafe { sys::cwist_pb_reader_init(&mut raw, data.as_ptr().cast(), data.len()) };
        Reader {
            raw,
            _data: PhantomData,
        }
    }

    /// The offset of the next unread byte.
    pub fn position(&self) -> usize {
        self.raw.pos
    }

    /// Reads a bare varint.
    pub fn read_varint(&mut self) -> Result<u64, Error> {
        let mut out = 0u64;
        // SAFETY: the reader and its input are live.
        rc(
            unsafe { sys::cwist_pb_read_varint(&mut self.raw, &mut out) },
            "cwist_pb_read_varint",
        )?;
        Ok(out)
    }

    /// Reads the next field: `Ok(None)` at the end of the input, an error
    /// for malformed data (including the group wire types).
    pub fn read_field(&mut self) -> Result<Option<Field<'a>>, Error> {
        // SAFETY: an all-zero field is valid; the call fills it.
        let mut field: sys::cwist_pb_field = unsafe { std::mem::zeroed() };
        // SAFETY: the reader and its input are live.
        match unsafe { sys::cwist_pb_read_field(&mut self.raw, &mut field) } {
            0 => return Ok(None),
            1 => {}
            _ => return Err(Error::Call("cwist_pb_read_field")),
        }
        // SAFETY: for the length-carrying wire types CWIST checked that
        // bytes/len lie inside the input, which lives for 'a.
        let bytes: &'a [u8] = unsafe { crate::support::bytes(field.bytes.cast(), field.len) };
        let value = match field.wire_type {
            sys::CWIST_PB_VARINT => Value::Varint(field.varint),
            sys::CWIST_PB_LEN => Value::Bytes(bytes),
            sys::CWIST_PB_32BIT => {
                let b: [u8; 4] = bytes
                    .try_into()
                    .map_err(|_| Error::Call("cwist_pb_read_field"))?;
                Value::Fixed32(u32::from_le_bytes(b))
            }
            sys::CWIST_PB_64BIT => {
                let b: [u8; 8] = bytes
                    .try_into()
                    .map_err(|_| Error::Call("cwist_pb_read_field"))?;
                Value::Fixed64(u64::from_le_bytes(b))
            }
            _ => return Err(Error::Call("cwist_pb_read_field")),
        };
        Ok(Some(Field {
            number: field.number,
            value,
        }))
    }

    /// Skips a field just read. [`Reader::read_field`] has already moved
    /// past the value, so this only mirrors `cwist_pb_skip_field` for code
    /// ported from C.
    pub fn skip_field(&mut self, field: &Field<'a>) -> Result<(), Error> {
        // SAFETY: an all-zero field is valid.
        let mut raw: sys::cwist_pb_field = unsafe { std::mem::zeroed() };
        raw.number = field.number;
        // SAFETY: reader and field are live for the call.
        rc(
            unsafe { sys::cwist_pb_skip_field(&mut self.raw, &raw) },
            "cwist_pb_skip_field",
        )
    }
}

/// ZigZag-encodes a signed value for `sint32`/`sint64` fields.
pub fn zigzag_encode(value: i64) -> u64 {
    // SAFETY: a pure function.
    unsafe { sys::cwist_pb_zigzag_encode(value) }
}

/// Reverses [`zigzag_encode`].
pub fn zigzag_decode(value: u64) -> i64 {
    // SAFETY: a pure function.
    unsafe { sys::cwist_pb_zigzag_decode(value) }
}

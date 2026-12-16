//! Sequenced chunks: split a message into numbered chunks that can travel
//! out of order (datagrams, frames) and reassemble them, with an optional
//! authenticated envelope ([`auth`]).

use crate::support::bytes;
use cwist_sys as sys;
use std::ptr::{self, NonNull};

/// The size of a chunk header in bytes.
pub const HEADER_SIZE: usize = sys::CWIST_SEQ_HEADER_SIZE as usize;
/// The default payload size of a full chunk.
pub const DEFAULT_CHUNK_PAYLOAD: u16 = sys::CWIST_SEQ_DEFAULT_CHUNK_PAYLOAD as u16;

/// A parsed chunk. The payload borrows the bytes it was parsed from.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Chunk<'a> {
    /// The 1-based sequence number.
    pub seq: u16,
    /// The number of chunks in the message.
    pub total: u16,
    /// The payload size of a full chunk of this message.
    pub chunk_size: u16,
    /// The payload bytes of this chunk.
    pub payload: &'a [u8],
}

impl<'a> Chunk<'a> {
    /// # Safety
    /// `raw.payload` points to `raw.payload_len` bytes valid for `'a`.
    pub(crate) unsafe fn from_sys(raw: &sys::cwist_seq_chunk_t) -> Chunk<'a> {
        Chunk {
            seq: raw.seq,
            total: raw.total,
            chunk_size: raw.chunk_size,
            // SAFETY: guaranteed by the caller.
            payload: unsafe { bytes(raw.payload.cast(), raw.payload_len.into()) },
        }
    }

    /// Parses header and payload from the bytes of one chunk. `None` when
    /// the header is invalid or the length does not match it.
    pub fn parse(data: &'a [u8]) -> Option<Chunk<'a>> {
        // SAFETY: an all-zero chunk is a valid value to overwrite.
        let mut raw: sys::cwist_seq_chunk_t = unsafe { std::mem::zeroed() };
        // SAFETY: data holds data.len() bytes; on success raw.payload
        // points into data, which lives for 'a.
        unsafe {
            sys::cwist_seq_chunk_parse(data.as_ptr(), data.len(), &mut raw)
                .then(|| Chunk::from_sys(&raw))
        }
    }

    fn to_sys(self) -> Option<sys::cwist_seq_chunk_t> {
        Some(sys::cwist_seq_chunk_t {
            seq: self.seq,
            total: self.total,
            payload_len: u16::try_from(self.payload.len()).ok()?,
            chunk_size: self.chunk_size,
            payload: self.payload.as_ptr(),
        })
    }
}

/// The 8-byte header of a chunk.
pub fn build_header(seq: u16, total: u16, payload_len: u16, chunk_size: u16) -> [u8; HEADER_SIZE] {
    let mut out = [0u8; HEADER_SIZE];
    // SAFETY: out holds CWIST_SEQ_HEADER_SIZE bytes.
    unsafe {
        sys::cwist_seq_chunk_build_header(out.as_mut_ptr(), seq, total, payload_len, chunk_size)
    };
    out
}

/// Splits `data` into chunks (header and payload each) of at most
/// `chunk_payload_size` payload bytes. `None` for a zero chunk size, a
/// message that needs too many chunks, or an allocation failure.
pub fn split(data: &[u8], chunk_payload_size: u16) -> Option<Vec<Vec<u8>>> {
    // SAFETY: an all-zero message is the empty state split overwrites.
    let mut message: sys::cwist_seq_message_t = unsafe { std::mem::zeroed() };
    // SAFETY: data holds data.len() bytes; message is writable.
    if !unsafe { sys::cwist_seq_split(data.as_ptr(), data.len(), chunk_payload_size, &mut message) }
    {
        return None;
    }
    let chunks = (0..message.count)
        .map(|i| {
            // SAFETY: after a successful split both arrays hold `count`
            // entries and chunk i holds chunk_lens[i] bytes.
            unsafe { bytes((*message.chunks.add(i)).cast(), *message.chunk_lens.add(i)) }.to_vec()
        })
        .collect();
    // SAFETY: the message came from cwist_seq_split and is freed once.
    unsafe { sys::cwist_seq_message_free(&mut message) };
    Some(chunks)
}

/// Reassembles one message from its chunks, in any order; destroyed on
/// drop. `Send`, not `Sync`.
pub struct Assembler {
    raw: NonNull<sys::cwist_seq_assembler_t>,
}

// SAFETY: the assembler has no thread affinity.
unsafe impl Send for Assembler {}

impl Assembler {
    /// An empty assembler with the default size limit of 64 MiB. Prefer
    /// [`Assembler::with_limit`] for chunks from the network.
    pub fn new() -> Option<Assembler> {
        // SAFETY: no arguments; NULL means allocation failure.
        NonNull::new(unsafe { sys::cwist_seq_assembler_create() }).map(|raw| Assembler { raw })
    }

    /// An empty assembler whose reassembly buffer never exceeds `max_len`
    /// bytes: a chunk that would lie beyond it is rejected, so a message
    /// longer than `max_len` never completes. Zero selects the default
    /// limit.
    pub fn with_limit(max_len: usize) -> Option<Assembler> {
        // SAFETY: NULL means allocation failure.
        NonNull::new(unsafe { sys::cwist_seq_assembler_create_limited(max_len) })
            .map(|raw| Assembler { raw })
    }

    /// Adds a chunk. Returns `false` when the chunk does not fit the
    /// message being assembled; a duplicate is accepted and ignored.
    pub fn feed(&mut self, chunk: &Chunk<'_>) -> bool {
        let Some(raw) = chunk.to_sys() else {
            return false;
        };
        // SAFETY: the assembler is live; the chunk and its payload are
        // read (copied) during the call.
        unsafe { sys::cwist_seq_assembler_feed(self.raw.as_ptr(), &raw) }
    }

    /// Whether every chunk has arrived.
    pub fn is_complete(&self) -> bool {
        // SAFETY: the assembler is live.
        unsafe { sys::cwist_seq_assembler_is_complete(self.raw.as_ptr()) }
    }

    /// The sequence numbers still missing: the chunks to ask the sender
    /// for again. Empty before the first chunk and when complete.
    pub fn missing(&self) -> Vec<u16> {
        // SAFETY: the assembler is live; a NULL output only counts.
        let count = unsafe {
            sys::cwist_seq_assembler_recovery_targets(self.raw.as_ptr(), ptr::null_mut(), 0)
        };
        let mut out = vec![0u16; count];
        // SAFETY: out holds `count` entries.
        let again = unsafe {
            sys::cwist_seq_assembler_recovery_targets(
                self.raw.as_ptr(),
                out.as_mut_ptr(),
                out.len(),
            )
        };
        out.truncate(again.min(count));
        out
    }

    /// The assembled message, once complete.
    pub fn data(&self) -> Option<&[u8]> {
        let mut data = ptr::null();
        let mut len = 0usize;
        // SAFETY: the assembler is live; the bytes stay valid until it is
        // reset or destroyed, both of which need `&mut self` or ownership.
        unsafe {
            sys::cwist_seq_assembler_get_data(self.raw.as_ptr(), &mut data, &mut len)
                .then(|| bytes(data.cast(), len))
        }
    }

    /// Discards the current message so a new one can be assembled.
    pub fn reset(&mut self) {
        // SAFETY: the assembler is live and exclusively borrowed.
        unsafe { sys::cwist_seq_assembler_reset(self.raw.as_ptr()) };
    }
}

impl Drop for Assembler {
    fn drop(&mut self) {
        // SAFETY: the assembler is live and owned by this value.
        unsafe { sys::cwist_seq_assembler_destroy(self.raw.as_ptr()) };
    }
}

/// The authenticated chunk envelope: each chunk carries a message id, a
/// nonce and an HMAC tag under a per-session key, and replays are
/// rejected.
pub mod auth {
    use super::Chunk;
    use crate::support::{bytes, CBuf};
    use cwist_sys as sys;
    use std::ptr::{self, NonNull};

    /// The size of the session key.
    pub const KEY_SIZE: usize = sys::CWIST_SEQ_AUTH_KEY_SIZE as usize;
    /// The size of a session id.
    pub const SESSION_ID_SIZE: usize = sys::CWIST_SEQ_AUTH_SESSION_ID_SIZE as usize;
    /// The size of a message id.
    pub const MESSAGE_ID_SIZE: usize = sys::CWIST_SEQ_AUTH_MESSAGE_ID_SIZE as usize;
    /// The size of a chunk nonce.
    pub const NONCE_SIZE: usize = sys::CWIST_SEQ_AUTH_NONCE_SIZE as usize;

    /// A message id.
    pub type MessageId = [u8; MESSAGE_ID_SIZE];
    /// A chunk nonce.
    pub type Nonce = [u8; NONCE_SIZE];

    fn random<const N: usize>() -> Option<[u8; N]> {
        let mut out = [0u8; N];
        // SAFETY: out holds N bytes.
        unsafe { sys::cwist_seq_auth_random(out.as_mut_ptr(), N) }.then_some(out)
    }

    /// A random message id from the system's secure generator.
    pub fn random_message_id() -> Option<MessageId> {
        random()
    }

    /// A random nonce. Every transmission of a chunk, including a
    /// retransmission, needs a new one.
    pub fn random_nonce() -> Option<Nonce> {
        random()
    }

    /// The session state of one side: the key, the session id and the
    /// replay windows. Destroyed on drop. `Send + Sync`: the replay
    /// caches are behind a lock.
    pub struct Context {
        raw: NonNull<sys::cwist_seq_auth_context_t>,
    }

    // SAFETY: the context guards its mutable state with a mutex and has
    // no thread affinity.
    unsafe impl Send for Context {}
    // SAFETY: as above.
    unsafe impl Sync for Context {}

    impl Context {
        /// A context for the session `session_id` with its secret `key`.
        /// `replay_window` is the number of nonces and of completed
        /// message ids remembered. `None` for a zero window or on
        /// allocation failure.
        pub fn new(
            key: &[u8; KEY_SIZE],
            session_id: &[u8; SESSION_ID_SIZE],
            replay_window: usize,
        ) -> Option<Context> {
            // SAFETY: both arrays have the sizes the call reads; it
            // copies them.
            NonNull::new(unsafe {
                sys::cwist_seq_auth_context_create(key.as_ptr(), session_id.as_ptr(), replay_window)
            })
            .map(|raw| Context { raw })
        }

        /// Wraps one chunk from [`split`](super::split) in the
        /// authenticated envelope. `None` when `chunk` is not a valid
        /// chunk.
        pub fn wrap(&self, message_id: &MessageId, nonce: &Nonce, chunk: &[u8]) -> Option<Vec<u8>> {
            let mut out: *mut u8 = ptr::null_mut();
            let mut out_len = 0usize;
            // SAFETY: the context is live; every input is read for the
            // call; on success `out` is a cwist_alloc buffer of out_len
            // bytes this call owns.
            let ok = unsafe {
                sys::cwist_seq_auth_wrap(
                    self.raw.as_ptr(),
                    message_id.as_ptr(),
                    nonce.as_ptr(),
                    chunk.as_ptr(),
                    chunk.len(),
                    &mut out,
                    &mut out_len,
                )
            };
            let buf = CBuf::new(out.cast(), sys::cwist_free)?;
            // SAFETY: the buffer holds out_len bytes until the guard drops.
            ok.then(|| unsafe { bytes(buf.as_ptr().cast(), out_len) }.to_vec())
        }

        /// Verifies an envelope and returns its message id and chunk.
        /// `None` for a wrong tag, a malformed envelope, a nonce seen
        /// before, or a message id already marked complete. A verified
        /// envelope consumes its nonce.
        pub fn unwrap<'a>(&self, data: &'a [u8]) -> Option<(MessageId, Chunk<'a>)> {
            // SAFETY: all-zero values are valid for both output structs.
            let mut metadata: sys::cwist_seq_auth_metadata_t = unsafe { std::mem::zeroed() };
            // SAFETY: as above.
            let mut chunk: sys::cwist_seq_chunk_t = unsafe { std::mem::zeroed() };
            // SAFETY: the context is live; data holds data.len() bytes; on
            // success chunk.payload points into data, which lives for 'a.
            unsafe {
                sys::cwist_seq_auth_unwrap(
                    self.raw.as_ptr(),
                    data.as_ptr(),
                    data.len(),
                    &mut metadata,
                    &mut chunk,
                )
                .then(|| (metadata.message_id, Chunk::from_sys(&chunk)))
            }
        }

        /// Records a message as fully received: later envelopes with its
        /// id are rejected.
        pub fn mark_complete(&self, message_id: &MessageId) {
            // SAFETY: the context is live; the id has the size read.
            unsafe { sys::cwist_seq_auth_mark_complete(self.raw.as_ptr(), message_id.as_ptr()) };
        }
    }

    impl Drop for Context {
        fn drop(&mut self) {
            // SAFETY: the context is live and owned by this value.
            unsafe { sys::cwist_seq_auth_context_destroy(self.raw.as_ptr()) };
        }
    }
}

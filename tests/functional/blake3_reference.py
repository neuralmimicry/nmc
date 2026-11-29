"""Pure-Python BLAKE3 (hash and keyed hash), for tests only.

This follows the structure of the BLAKE3 reference implementation
(reference_impl/reference_impl.rs in the BLAKE3 repository). It is slow and
intended only to sign Tracey-style discovery announcements in functional tests
without a third-party Python package. Production code uses the upstream C
implementation (see nmc_server/CMakeLists.txt).
"""

from __future__ import annotations

import struct

OUT_LEN = 32
KEY_LEN = 32
BLOCK_LEN = 64
CHUNK_LEN = 1024

CHUNK_START = 1 << 0
CHUNK_END = 1 << 1
PARENT = 1 << 2
ROOT = 1 << 3
KEYED_HASH = 1 << 4

IV = (
    0x6A09E667, 0xBB67AE85, 0x3C6EF372, 0xA54FF53A,
    0x510E527F, 0x9B05688C, 0x1F83D9AB, 0x5BE0CD19,
)
MSG_PERMUTATION = (2, 6, 3, 10, 7, 0, 4, 13, 1, 11, 12, 5, 9, 14, 15, 8)
MASK = 0xFFFFFFFF


def _rotr(value: int, bits: int) -> int:
    return ((value >> bits) | (value << (32 - bits))) & MASK


def _g(state: list[int], a: int, b: int, c: int, d: int, mx: int, my: int) -> None:
    state[a] = (state[a] + state[b] + mx) & MASK
    state[d] = _rotr(state[d] ^ state[a], 16)
    state[c] = (state[c] + state[d]) & MASK
    state[b] = _rotr(state[b] ^ state[c], 12)
    state[a] = (state[a] + state[b] + my) & MASK
    state[d] = _rotr(state[d] ^ state[a], 8)
    state[c] = (state[c] + state[d]) & MASK
    state[b] = _rotr(state[b] ^ state[c], 7)


def _round(state: list[int], m: list[int]) -> None:
    _g(state, 0, 4, 8, 12, m[0], m[1])
    _g(state, 1, 5, 9, 13, m[2], m[3])
    _g(state, 2, 6, 10, 14, m[4], m[5])
    _g(state, 3, 7, 11, 15, m[6], m[7])
    _g(state, 0, 5, 10, 15, m[8], m[9])
    _g(state, 1, 6, 11, 12, m[10], m[11])
    _g(state, 2, 7, 8, 13, m[12], m[13])
    _g(state, 3, 4, 9, 14, m[14], m[15])


def _compress(cv: list[int], block_words: list[int], counter: int, block_len: int, flags: int) -> list[int]:
    state = list(cv) + list(IV[:4]) + [counter & MASK, (counter >> 32) & MASK, block_len, flags]
    block = list(block_words)
    for round_index in range(7):
        _round(state, block)
        if round_index < 6:
            block = [block[i] for i in MSG_PERMUTATION]
    for i in range(8):
        state[i] ^= state[i + 8]
        state[i + 8] ^= cv[i]
    return state


def _words(block: bytes) -> list[int]:
    return list(struct.unpack("<16I", block.ljust(BLOCK_LEN, b"\0")))


class _Output:
    def __init__(self, input_cv: list[int], block_words: list[int], counter: int, block_len: int, flags: int):
        self.input_cv = input_cv
        self.block_words = block_words
        self.counter = counter
        self.block_len = block_len
        self.flags = flags

    def chaining_value(self) -> list[int]:
        return _compress(self.input_cv, self.block_words, self.counter, self.block_len, self.flags)[:8]

    def root_bytes(self, length: int) -> bytes:
        out = bytearray()
        block_counter = 0
        while len(out) < length:
            words = _compress(self.input_cv, self.block_words, block_counter, self.block_len, self.flags | ROOT)
            out += struct.pack("<16I", *words)
            block_counter += 1
        return bytes(out[:length])


class _ChunkState:
    def __init__(self, key_words: list[int], chunk_counter: int, flags: int):
        self.cv = list(key_words)
        self.chunk_counter = chunk_counter
        self.block = bytearray()
        self.blocks_compressed = 0
        self.flags = flags

    def length(self) -> int:
        return BLOCK_LEN * self.blocks_compressed + len(self.block)

    def _start_flag(self) -> int:
        return CHUNK_START if self.blocks_compressed == 0 else 0

    def update(self, data: bytes) -> None:
        while data:
            if len(self.block) == BLOCK_LEN:
                self.cv = _compress(self.cv, _words(bytes(self.block)), self.chunk_counter, BLOCK_LEN,
                                    self.flags | self._start_flag())[:8]
                self.blocks_compressed += 1
                self.block = bytearray()
            take = min(BLOCK_LEN - len(self.block), len(data))
            self.block += data[:take]
            data = data[take:]

    def output(self) -> _Output:
        return _Output(self.cv, _words(bytes(self.block)), self.chunk_counter, len(self.block),
                       self.flags | self._start_flag() | CHUNK_END)


def _parent_output(left: list[int], right: list[int], key_words: list[int], flags: int) -> _Output:
    return _Output(key_words, left + right, 0, BLOCK_LEN, PARENT | flags)


def _hash(data: bytes, key_words: list[int], flags: int) -> bytes:
    stack: list[list[int]] = []
    chunk = _ChunkState(key_words, 0, flags)
    while data:
        if chunk.length() == CHUNK_LEN:
            chunk_cv = chunk.output().chaining_value()
            total_chunks = chunk.chunk_counter + 1
            while total_chunks & 1 == 0:
                chunk_cv = _parent_output(stack.pop(), chunk_cv, key_words, flags).chaining_value()
                total_chunks >>= 1
            stack.append(chunk_cv)
            chunk = _ChunkState(key_words, chunk.chunk_counter + 1, flags)
        take = min(CHUNK_LEN - chunk.length(), len(data))
        chunk.update(data[:take])
        data = data[take:]
    output = chunk.output()
    for left in reversed(stack):
        output = _parent_output(left, output.chaining_value(), key_words, flags)
    return output.root_bytes(OUT_LEN)


def blake3(data: bytes) -> bytes:
    return _hash(bytes(data), list(IV), 0)


def blake3_keyed(key: bytes, data: bytes) -> bytes:
    if len(key) != KEY_LEN:
        raise ValueError("BLAKE3 keyed hash needs a 32-byte key")
    return _hash(bytes(data), list(struct.unpack("<8I", key)), KEYED_HASH)


def _self_check() -> None:
    expected = "6437b3ac38465133ffb63b75273a8db548c558465d79db03fd359c6cd5bd9d85"
    if blake3(b"abc").hex() != expected:
        raise AssertionError("pure-Python BLAKE3 does not match the reference vector")


_self_check()

#!/usr/bin/env python3
"""Lossless FLAC writer and reader for mono 16-bit PCM, in pure Python with numpy.

The repository has no FLAC encoder and the CI images carry no ffmpeg or flac
binary, so the voice pack export writes its own. The encoder uses fixed
predictors of order 0 to 4 with partitioned Rice coding, and falls back to a
constant or verbatim subframe. The decoder reads exactly those subframe types
and refuses everything else, so it checks this writer and never has to be
trusted with a stranger's file. Decoding in the game is done by miniaudio.
"""

from __future__ import annotations

import hashlib
import struct
from typing import NamedTuple, Sequence

import numpy as np

BLOCK_SIZE = 4096
MAX_RICE_PARAMETER = 14
MAX_PARTITION_ORDER = 8
SAMPLE_BITS = 16
MAX_DECODED_SAMPLES = 48000 * 600
_STREAMINFO_SIZE = 34


class FlacError(ValueError):
    """The stream is not one this module writes, or it is damaged."""


def _make_crc_table(polynomial: int, width: int) -> list[int]:
    top = 1 << (width - 1)
    mask = (1 << width) - 1
    table = []
    for byte in range(256):
        value = byte << (width - 8)
        for _ in range(8):
            value = ((value << 1) ^ polynomial) & mask if value & top else (value << 1) & mask
        table.append(value)
    return table


_CRC8 = _make_crc_table(0x07, 8)
_CRC16 = _make_crc_table(0x8005, 16)


def _crc8(data: bytes) -> int:
    crc = 0
    for byte in data:
        crc = _CRC8[crc ^ byte]
    return crc


def _crc16(data: bytes) -> int:
    crc = 0
    for byte in data:
        crc = ((crc << 8) & 0xFFFF) ^ _CRC16[(crc >> 8) ^ byte]
    return crc


def _utf8_number(value: int) -> bytes:
    if value < 0x80:
        return bytes([value])
    if value < 0x800:
        return bytes([0xC0 | (value >> 6), 0x80 | (value & 0x3F)])
    if value < 0x10000:
        return bytes([0xE0 | (value >> 12), 0x80 | ((value >> 6) & 0x3F), 0x80 | (value & 0x3F)])
    if value < 0x200000:
        return bytes([0xF0 | (value >> 18), 0x80 | ((value >> 12) & 0x3F),
                      0x80 | ((value >> 6) & 0x3F), 0x80 | (value & 0x3F)])
    raise FlacError("too many frames for this writer")


class _BitWriter:
    """Collects bits as numpy arrays and packs them at the end."""

    def __init__(self) -> None:
        self._parts: list[np.ndarray] = []
        self._length = 0

    def uint(self, value: int, bits: int) -> None:
        if bits == 0:
            return
        shifts = np.arange(bits - 1, -1, -1, dtype=np.uint64)
        self._parts.append(((np.uint64(value) >> shifts) & np.uint64(1)).astype(np.uint8))
        self._length += bits

    def sint(self, value: int, bits: int) -> None:
        self.uint(value & ((1 << bits) - 1), bits)

    def rice(self, folded: np.ndarray, parameter: int) -> None:
        """Appends each value as q zero bits, a one bit, then `parameter` low bits."""
        if folded.size == 0:
            return
        quotient = (folded >> parameter).astype(np.int64)
        lengths = quotient + 1 + parameter
        ends = np.cumsum(lengths)
        starts = ends - lengths
        bits = np.zeros(int(ends[-1]), dtype=np.uint8)
        bits[starts + quotient] = 1
        for bit in range(parameter):
            position = starts + quotient + 1 + bit
            bits[position] = ((folded >> (parameter - 1 - bit)) & 1).astype(np.uint8)
        self._parts.append(bits)
        self._length += int(ends[-1])

    def bit_length(self) -> int:
        return self._length

    def finish(self) -> bytes:
        """Pads with zero bits to a whole byte."""
        if self._length % 8:
            self._parts.append(np.zeros(8 - self._length % 8, dtype=np.uint8))
        if not self._parts:
            return b""
        return np.packbits(np.concatenate(self._parts)).tobytes()


def _fold(residual: np.ndarray) -> np.ndarray:
    return np.where(residual >= 0, residual << 1, ((-residual) << 1) - 1).astype(np.int64)


def _residual(samples: np.ndarray, order: int) -> np.ndarray:
    values = samples.astype(np.int64)
    for _ in range(order):
        values = np.diff(values)
    return values  # length n - order, as the decoder expects after the warm-up samples


def _best_partitioning(folded: np.ndarray, block: int, order: int) -> tuple[int, list[int], int]:
    """Returns (partition_order, rice parameters, payload bits) with the fewest bits."""
    best: tuple[int, list[int], int] | None = None
    partition_order = 0
    while partition_order <= MAX_PARTITION_ORDER and block % (1 << partition_order) == 0:
        size = block >> partition_order
        if size <= order:
            break
        parameters: list[int] = []
        total = 0
        position = 0
        for index in range(1 << partition_order):
            count = size - order if index == 0 else size
            chunk = folded[position:position + count]
            position += count
            choice = _best_parameter(chunk)
            parameters.append(choice[0])
            total += choice[1] + 4
        if best is None or total < best[2]:
            best = (partition_order, parameters, total)
        partition_order += 1
    if best is None:
        raise FlacError("block cannot be partitioned")
    return best


def _best_parameter(chunk: np.ndarray) -> tuple[int, int]:
    count = chunk.size
    best_parameter, best_bits = 0, None
    for parameter in range(MAX_RICE_PARAMETER + 1):
        bits = count * (1 + parameter) + int((chunk >> parameter).sum())
        if best_bits is None or bits < best_bits:
            best_parameter, best_bits = parameter, bits
    return best_parameter, int(best_bits)


def _encode_subframe(writer: _BitWriter, samples: np.ndarray) -> None:
    block = samples.size
    if block > 0 and bool((samples == samples[0]).all()):
        writer.uint(0, 1)
        writer.uint(0, 6)
        writer.uint(0, 1)
        writer.sint(int(samples[0]), SAMPLE_BITS)
        return
    best: tuple[int, int, np.ndarray, int, list[int]] | None = None
    for order in range(0, min(4, block - 1) + 1):
        folded = _fold(_residual(samples, order))
        partition_order, parameters, payload_bits = _best_partitioning(folded, block, order)
        bits = order * SAMPLE_BITS + 6 + payload_bits
        if best is None or bits < best[0]:
            best = (bits, order, folded, partition_order, parameters)
    assert best is not None
    bits, order, folded, partition_order, parameters = best
    if bits >= block * SAMPLE_BITS:
        writer.uint(0, 1)
        writer.uint(1, 6)
        writer.uint(0, 1)
        for value in samples.tolist():
            writer.sint(value, SAMPLE_BITS)
        return
    writer.uint(0, 1)
    writer.uint(8 + order, 6)
    writer.uint(0, 1)
    for value in samples[:order].tolist():
        writer.sint(value, SAMPLE_BITS)
    writer.uint(0, 2)  # Rice coding with 4-bit parameters
    writer.uint(partition_order, 4)
    size = block >> partition_order
    position = 0
    for index, parameter in enumerate(parameters):
        count = size - order if index == 0 else size
        writer.uint(parameter, 4)
        writer.rice(folded[position:position + count], parameter)
        position += count


def _block_size_code(block: int) -> tuple[int, bytes]:
    if block == BLOCK_SIZE:
        return 12, b""
    return 7, struct.pack(">H", block - 1)


def encode(samples: Sequence[int] | np.ndarray, sample_rate: int = 48000) -> bytes:
    """Encodes mono int16 samples to a FLAC stream."""
    data = np.asarray(samples)
    if data.ndim != 1 or data.size == 0:
        raise FlacError("a clip needs at least one mono sample")
    if data.min() < -32768 or data.max() > 32767:
        raise FlacError("samples are not 16 bit")
    data = data.astype(np.int16)
    if not 1 <= sample_rate < (1 << 20):
        raise FlacError("sample rate out of range")
    frames: list[bytes] = []
    for number, start in enumerate(range(0, data.size, BLOCK_SIZE)):
        block = data[start:start + BLOCK_SIZE].astype(np.int64)
        size_code, size_extra = _block_size_code(block.size)
        header = bytes([0xFF, 0xF8, (size_code << 4) | 0, (0 << 4) | (4 << 1)])
        header += _utf8_number(number) + size_extra
        header += bytes([_crc8(header)])
        writer = _BitWriter()
        _encode_subframe(writer, block)
        body = header + writer.finish()
        frames.append(body + struct.pack(">H", _crc16(body)))
    md5 = hashlib.md5(data.astype("<i2").tobytes()).digest()
    sizes = [len(frame) for frame in frames]
    info = struct.pack(">HH", BLOCK_SIZE, BLOCK_SIZE)
    info += min(sizes).to_bytes(3, "big") + max(sizes).to_bytes(3, "big")
    packed = (sample_rate << 44) | (0 << 41) | ((SAMPLE_BITS - 1) << 36) | data.size
    info += packed.to_bytes(8, "big") + md5
    assert len(info) == _STREAMINFO_SIZE
    return b"fLaC" + bytes([0x80, 0, 0, _STREAMINFO_SIZE]) + info + b"".join(frames)


class _BitReader:
    def __init__(self, data: bytes, position: int) -> None:
        self._bits = np.unpackbits(np.frombuffer(data, dtype=np.uint8)).tolist()
        self.position = position * 8

    def uint(self, count: int) -> int:
        end = self.position + count
        if end > len(self._bits):
            raise FlacError("stream ends inside a frame")
        value = 0
        for bit in self._bits[self.position:end]:
            value = (value << 1) | bit
        self.position = end
        return value

    def sint(self, count: int) -> int:
        value = self.uint(count)
        return value - (1 << count) if value >> (count - 1) else value

    def rice(self, parameter: int) -> int:
        bits = self._bits
        position = self.position
        quotient = 0
        limit = len(bits)
        while position < limit and bits[position] == 0:
            quotient += 1
            position += 1
        if position >= limit or quotient > (1 << 20):
            raise FlacError("bad Rice code")
        position += 1
        value = quotient
        if parameter:
            if position + parameter > limit:
                raise FlacError("stream ends inside a frame")
            low = 0
            for bit in bits[position:position + parameter]:
                low = (low << 1) | bit
            position += parameter
            value = (quotient << parameter) | low
        self.position = position
        return value

    def align(self) -> int:
        self.position = (self.position + 7) // 8 * 8
        return self.position // 8


def _decode_utf8_number(data: bytes, position: int) -> tuple[int, int]:
    if position >= len(data):
        raise FlacError("stream ends inside a frame header")
    first = data[position]
    for continuation, marker, mask in ((0, 0x00, 0x80), (1, 0xC0, 0xE0), (2, 0xE0, 0xF0), (3, 0xF0, 0xF8)):
        if first & mask == marker:
            value = first & (0x7F >> (continuation + 1))
            if position + continuation >= len(data):
                raise FlacError("stream ends inside a frame header")
            for offset in range(1, continuation + 1):
                value = (value << 6) | (data[position + offset] & 0x3F)
            return value, position + continuation + 1
    raise FlacError("bad frame number")


class StreamInfo(NamedTuple):
    sample_rate: int
    channels: int
    bits: int
    samples: int
    md5: bytes


def read_streaminfo(data: bytes) -> StreamInfo:
    """The header of a stream, without decoding any audio."""
    if data[:4] != b"fLaC" or len(data) < 8 + _STREAMINFO_SIZE:
        raise FlacError("not a FLAC stream")
    if data[4] != 0x80 or data[5:8] != bytes([0, 0, _STREAMINFO_SIZE]):
        raise FlacError("expected one STREAMINFO block")
    info = data[8:8 + _STREAMINFO_SIZE]
    packed = int.from_bytes(info[10:18], "big")
    return StreamInfo(packed >> 44, ((packed >> 41) & 7) + 1, ((packed >> 36) & 31) + 1,
                      packed & ((1 << 36) - 1), info[18:34])


def decode(data: bytes) -> tuple[np.ndarray, int]:
    """Returns (int16 samples, sample rate) of a stream written by `encode`."""
    sample_rate, channels, bits, total, md5 = read_streaminfo(data)
    if channels != 1 or bits != SAMPLE_BITS:
        raise FlacError("only mono 16 bit streams are supported")
    if total > MAX_DECODED_SAMPLES:
        raise FlacError("stream is longer than this reader accepts")
    position = 8 + _STREAMINFO_SIZE
    out: list[np.ndarray] = []
    produced = 0
    while produced < total:
        start = position
        if data[position:position + 2] != b"\xff\xf8":
            raise FlacError("lost frame sync")
        if position + 4 > len(data):
            raise FlacError("stream ends inside a frame header")
        size_code = data[position + 2] >> 4
        if data[position + 2] & 0x0F != 0 or data[position + 3] != (4 << 1):
            raise FlacError("unsupported frame header")
        _, position = _decode_utf8_number(data, position + 4)
        if size_code == 12:
            block = BLOCK_SIZE
        elif size_code == 7:
            block = int.from_bytes(data[position:position + 2], "big") + 1
            position += 2
        else:
            raise FlacError("unsupported block size")
        if position >= len(data):
            raise FlacError("stream ends inside a frame header")
        if _crc8(data[start:position]) != data[position]:
            raise FlacError("frame header CRC mismatch")
        position += 1
        # The reader gets this frame's room only (a frame of this format is at most 2 bytes a
        # sample plus a few bytes of headers), so a stream of many frames is read in linear time.
        reader = _BitReader(data[position:position + block * 4 + 1024], 0)
        samples = _decode_subframe(reader, block)
        end = position + reader.align()
        if _crc16(data[start:end]) != int.from_bytes(data[end:end + 2], "big"):
            raise FlacError("frame CRC mismatch")
        position = end + 2
        out.append(samples)
        produced += block
    if produced != total or position != len(data):
        raise FlacError("sample count or length does not match STREAMINFO")
    pcm = np.concatenate(out).astype("<i2")
    if hashlib.md5(pcm.tobytes()).digest() != md5:
        raise FlacError("MD5 mismatch")
    return pcm, sample_rate


def _decode_subframe(reader: _BitReader, block: int) -> np.ndarray:
    if reader.uint(1) != 0:
        raise FlacError("bad subframe header")
    kind = reader.uint(6)
    if reader.uint(1) != 0:
        raise FlacError("wasted bits are not supported")
    if kind == 0:
        return np.full(block, reader.sint(SAMPLE_BITS), dtype=np.int64)
    if kind == 1:
        return np.array([reader.sint(SAMPLE_BITS) for _ in range(block)], dtype=np.int64)
    if not 8 <= kind <= 12:
        raise FlacError("unsupported subframe type")
    order = kind - 8
    warmup = [reader.sint(SAMPLE_BITS) for _ in range(order)]
    if reader.uint(2) != 0:
        raise FlacError("unsupported residual coding")
    partition_order = reader.uint(4)
    if block % (1 << partition_order) or (block >> partition_order) <= order:
        raise FlacError("bad partition order")
    size = block >> partition_order
    folded: list[int] = []
    for index in range(1 << partition_order):
        parameter = reader.uint(4)
        if parameter == 15:
            raise FlacError("escaped Rice partitions are not supported")
        for _ in range(size - order if index == 0 else size):
            folded.append(reader.rice(parameter))
    values = np.array(folded, dtype=np.int64)
    residual = np.where(values & 1, -((values + 1) >> 1), values >> 1)
    return _restore(np.array(warmup, dtype=np.int64), residual, order)


def _restore(warmup: np.ndarray, residual: np.ndarray, order: int) -> np.ndarray:
    """Inverts the order-n difference: the residual is the n-th difference of the signal."""
    sequence = residual
    for level in range(order - 1, -1, -1):
        initial = int(np.diff(warmup[:level + 1], n=level)[0]) if level else int(warmup[0])
        sequence = np.concatenate(([initial], initial + np.cumsum(sequence)))
    return sequence if order else residual

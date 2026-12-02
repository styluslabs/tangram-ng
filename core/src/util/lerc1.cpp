// LERC1 decoder - see lerc1.h
// Format derived from Esri LERC (Copyright 2015 - 2022 Esri, Apache License 2.0, https://github.com/Esri/lerc)

#include "util/lerc1.h"
#include <algorithm>
#include <cstring>

namespace Tangram {

namespace {

constexpr char LERC1_MAGIC[] = "CntZImage ";
constexpr size_t LERC1_MAGIC_LEN = sizeof(LERC1_MAGIC) - 1;
constexpr int LERC1_VERSION = 11;
constexpr int LERC1_TYPE_CNTZ = 8;
constexpr int LERC1_MAX_DIM = 20000;

struct Reader {
    const uint8_t* ptr;
    const uint8_t* end;

    size_t remaining() const { return size_t(end - ptr); }

    template<typename T> bool read(T& val) {
        if (remaining() < sizeof(T)) { return false; }
        std::memcpy(&val, ptr, sizeof(T));
        ptr += sizeof(T);
        return true;
    }

    // 1, 2, or 4 byte value, size selected by bits 6-7 of a flag byte: 0 -> 4 bytes, 1 -> 2 bytes, 2 -> 1 byte
    bool readVarFloat(int bits67, float& val) {
        if (bits67 == 0) { return read(val); }
        if (bits67 == 1) { int16_t s; if (!read(s)) { return false; } val = s; return true; }
        if (bits67 == 2) { int8_t c; if (!read(c)) { return false; } val = c; return true; }
        return false;
    }

    bool readVarUInt(int bits67, uint32_t& val) {
        if (bits67 == 0) { return read(val); }
        if (bits67 == 1) { uint16_t s; if (!read(s)) { return false; } val = s; return true; }
        if (bits67 == 2) { uint8_t c; if (!read(c)) { return false; } val = c; return true; }
        return false;
    }
};

// Unpack array of `count` unsigned ints; bits are packed MSB first within little-endian uint32 words,
//  with the final partial word truncated to the bytes actually needed
bool readBitStuffed(Reader& rd, uint32_t count, std::vector<uint32_t>& out) {
    uint8_t flag;
    if (!rd.read(flag)) { return false; }
    int numBits = flag & 63;
    uint32_t numElements = 0;
    if (numBits >= 32 || !rd.readVarUInt(flag >> 6, numElements)) { return false; }
    if (numElements != count) { return false; }

    out.assign(count, 0);
    if (numBits == 0 || count == 0) { return true; }

    uint64_t totalBits = uint64_t(count) * numBits;
    size_t numBytes = size_t((totalBits + 7) / 8);
    if (rd.remaining() < numBytes) { return false; }
    size_t numWords = size_t((totalBits + 31) / 32);
    std::vector<uint32_t> words(numWords, 0);
    std::memcpy(words.data(), rd.ptr, numBytes);
    rd.ptr += numBytes;
    // tail bytes of last word are stored in the high bytes of the word, so shift them up
    size_t tailBytes = numBytes & 3;
    if (tailBytes) { words.back() <<= 8*(4 - tailBytes); }

    const uint32_t* src = words.data();
    int bitPos = 0;
    for (uint32_t ii = 0; ii < count; ++ii) {
        uint32_t val = (*src << bitPos) >> (32 - numBits);
        bitPos += numBits;
        if (bitPos >= 32) {
            ++src;
            bitPos -= 32;
            // remaining low bits of value come from the next word
            if (bitPos > 0) { val |= *src >> (32 - bitPos); }
        }
        out[ii] = val;
    }
    return true;
}

// Run-length encoded bytes: int16 count n > 0 followed by n literal bytes, or n <= 0 followed by one byte
//  repeated -n times; terminated by n == -32768
bool readRLE(Reader rd, uint8_t* out, size_t outSize) {
    size_t idx = 0;
    int16_t cnt;
    if (!rd.read(cnt)) { return false; }
    while (cnt != -32768) {
        size_t n = size_t(cnt < 0 ? -cnt : cnt);
        if (idx + n > outSize) { return false; }
        if (cnt > 0) {
            if (rd.remaining() < n) { return false; }
            std::memcpy(out + idx, rd.ptr, n);
            rd.ptr += n;
        } else {
            uint8_t b;
            if (!rd.read(b)) { return false; }
            std::memset(out + idx, b, n);
        }
        idx += n;
        if (!rd.read(cnt)) { return false; }
    }
    return true;
}

struct Lerc1Image {
    int width = 0, height = 0;
    std::vector<float> z;
    std::vector<uint8_t> valid;  // empty if all pixels valid
    bool allInvalid = false;
    std::vector<uint32_t> tmp;

    bool isValid(size_t idx) const { return valid.empty() || valid[idx]; }
};

// Iterate over the tiles of the image as laid out by the encoder (last row/col of tiles takes remainder)
template<typename F>
bool forEachTile(const Lerc1Image& img, int numTilesVert, int numTilesHori, F&& fn) {
    if (numTilesVert <= 0 || numTilesHori <= 0) { return false; }
    for (int iTile = 0; iTile <= numTilesVert; ++iTile) {
        int tileH = img.height / numTilesVert;
        int i0 = iTile * tileH;
        if (iTile == numTilesVert) { tileH = img.height % numTilesVert; }
        if (tileH == 0) { continue; }
        for (int jTile = 0; jTile <= numTilesHori; ++jTile) {
            int tileW = img.width / numTilesHori;
            int j0 = jTile * tileW;
            if (jTile == numTilesHori) { tileW = img.width % numTilesHori; }
            if (tileW == 0) { continue; }
            if (!fn(i0, i0 + tileH, j0, j0 + tileW)) { return false; }
        }
    }
    return true;
}

// "count" part - we only care whether count > 0 (pixel valid)
bool readCntTile(Lerc1Image& img, Reader& rd, int i0, int i1, int j0, int j1) {
    uint8_t flag;
    if (!rd.read(flag)) { return false; }
    if (flag == 2 || flag == 3 || flag == 4) {  // tile is constant 0, -1 (invalid) or 1 (valid)
        uint8_t v = flag == 4 ? 1 : 0;
        for (int ii = i0; ii < i1; ++ii) {
            std::fill_n(&img.valid[size_t(ii)*img.width + j0], j1 - j0, v);
        }
        return true;
    }
    if ((flag & 63) > 4) { return false; }

    if (flag == 0) {  // uncompressed floats
        for (int ii = i0; ii < i1; ++ii) {
            for (int jj = j0; jj < j1; ++jj) {
                float cnt;
                if (!rd.read(cnt)) { return false; }
                img.valid[size_t(ii)*img.width + jj] = cnt > 0;
            }
        }
        return true;
    }

    float offset;
    if (!rd.readVarFloat(flag >> 6, offset)) { return false; }
    if (!readBitStuffed(rd, uint32_t((i1 - i0)*(j1 - j0)), img.tmp)) { return false; }
    const uint32_t* src = img.tmp.data();
    for (int ii = i0; ii < i1; ++ii) {
        for (int jj = j0; jj < j1; ++jj) {
            img.valid[size_t(ii)*img.width + jj] = offset + float(*src++) > 0;
        }
    }
    return true;
}

bool readZTile(Lerc1Image& img, Reader& rd, int i0, int i1, int j0, int j1, double maxZError, float maxZ) {
    uint8_t flag;
    if (!rd.read(flag)) { return false; }
    int bits67 = flag >> 6;
    flag &= 63;
    // z already initialized to 0 and invalid pixels are left 0, so constant 0 tile needs no action
    if (flag == 2) { return true; }
    if (flag > 3) { return false; }

    if (flag == 0) {  // uncompressed floats for valid pixels
        for (int ii = i0; ii < i1; ++ii) {
            for (int jj = j0; jj < j1; ++jj) {
                size_t idx = size_t(ii)*img.width + jj;
                if (img.isValid(idx) && !rd.read(img.z[idx])) { return false; }
            }
        }
        return true;
    }

    float offset;
    if (!rd.readVarFloat(bits67, offset)) { return false; }
    if (flag == 3) {  // constant tile
        for (int ii = i0; ii < i1; ++ii) {
            for (int jj = j0; jj < j1; ++jj) {
                size_t idx = size_t(ii)*img.width + jj;
                if (img.isValid(idx)) { img.z[idx] = offset; }
            }
        }
        return true;
    }

    uint32_t numValid = 0;
    if (img.valid.empty()) {
        numValid = uint32_t((i1 - i0)*(j1 - j0));
    } else {
        for (int ii = i0; ii < i1; ++ii) {
            const uint8_t* v = &img.valid[size_t(ii)*img.width];
            numValid += uint32_t(std::count(v + j0, v + j1, uint8_t(1)));
        }
    }
    if (!readBitStuffed(rd, numValid, img.tmp)) { return false; }
    const double invScale = 2 * maxZError;
    const uint32_t* src = img.tmp.data();
    for (int ii = i0; ii < i1; ++ii) {
        for (int jj = j0; jj < j1; ++jj) {
            size_t idx = size_t(ii)*img.width + jj;
            if (!img.isValid(idx)) { continue; }
            float z = float(offset + *src++ * invScale);
            img.z[idx] = std::min(z, maxZ);  // stay within original range
        }
    }
    return true;
}

struct PartHeader {
    int32_t numTilesVert, numTilesHori, numBytes;
    float maxVal;
};

bool readPart(Lerc1Image& img, Reader& rd, bool zPart, double maxZError) {
    PartHeader hdr;
    if (!rd.read(hdr.numTilesVert) || !rd.read(hdr.numTilesHori) || !rd.read(hdr.numBytes) ||
        !rd.read(hdr.maxVal)) { return false; }
    if (hdr.numBytes < 0 || size_t(hdr.numBytes) > rd.remaining()) { return false; }
    Reader part{rd.ptr, rd.ptr + hdr.numBytes};
    rd.ptr += hdr.numBytes;

    size_t numPixels = size_t(img.width)*img.height;
    if (zPart) {
        if (img.allInvalid) { return true; }
        return forEachTile(img, hdr.numTilesVert, hdr.numTilesHori, [&](int i0, int i1, int j0, int j1) {
            return readZTile(img, part, i0, i1, j0, j1, maxZError, hdr.maxVal);
        });
    }
    if (hdr.numTilesVert == 0 && hdr.numTilesHori == 0) {
        if (hdr.numBytes == 0) {  // constant count for all pixels
            img.allInvalid = !(hdr.maxVal > 0);
            return true;
        }
        // RLE compressed bit mask (MSB first)
        std::vector<uint8_t> bits((numPixels + 7)/8, 0);
        if (!readRLE(part, bits.data(), bits.size())) { return false; }
        img.valid.resize(numPixels);
        for (size_t kk = 0; kk < numPixels; ++kk) {
            img.valid[kk] = (bits[kk >> 3] >> (7 - (kk & 7))) & 1;
        }
        return true;
    }
    img.valid.assign(numPixels, 0);
    return forEachTile(img, hdr.numTilesVert, hdr.numTilesHori, [&](int i0, int i1, int j0, int j1) {
        return readCntTile(img, part, i0, i1, j0, j1);
    });
}

}  // namespace

bool isLerc1(const uint8_t* data, size_t length) {
    return length >= LERC1_MAGIC_LEN && std::memcmp(data, LERC1_MAGIC, LERC1_MAGIC_LEN) == 0;
}

bool decodeLerc1(const uint8_t* data, size_t length, std::vector<float>& out, int& width, int& height) {
    if (!isLerc1(data, length)) { return false; }
    Reader rd{data + LERC1_MAGIC_LEN, data + length};
    int32_t version, type, w, h;
    double maxZError;
    if (!rd.read(version) || !rd.read(type) || !rd.read(h) || !rd.read(w) || !rd.read(maxZError)) {
        return false;
    }
    if (version != LERC1_VERSION || type != LERC1_TYPE_CNTZ) { return false; }
    if (w <= 0 || h <= 0 || w > LERC1_MAX_DIM || h > LERC1_MAX_DIM) { return false; }

    Lerc1Image img;
    img.width = w;
    img.height = h;
    img.z.assign(size_t(w)*h, 0.f);
    if (!readPart(img, rd, false, maxZError) || !readPart(img, rd, true, maxZError)) { return false; }
    if (img.allInvalid) { std::fill(img.z.begin(), img.z.end(), 0.f); }

    width = w;
    height = h;
    out = std::move(img.z);
    return true;
}

}

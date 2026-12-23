#include "extension_zip.h"

#include <glib.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/obj_mac.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

int failures = 0;

void check(bool condition, const char *label) {
    if (!condition) {
        std::fprintf(stderr, "FAIL %s\n", label);
        failures++;
    }
}

using KeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;

struct ZipEntryInput {
    std::string name;
    std::string data;
};

uint32_t crc32_compute(const std::string &data) {
    uint32_t crc = 0xffffffffu;
    for (unsigned char b : data) {
        crc ^= b;
        for (int i = 0; i < 8; ++i)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

void append_u16(std::vector<uint8_t> &buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xffu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
}

void append_u32(std::vector<uint8_t> &buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xffu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xffu));
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xffu));
}

void append_bytes(std::vector<uint8_t> &buf, const void *ptr, size_t len) {
    const auto *p = static_cast<const uint8_t *>(ptr);
    buf.insert(buf.end(), p, p + len);
}

std::vector<uint8_t> build_zip_bytes(const std::vector<ZipEntryInput> &entries) {
    std::vector<uint8_t> out;
    std::vector<uint8_t> central;
    uint16_t count = 0;

    for (const auto &e : entries) {
        uint32_t offset = static_cast<uint32_t>(out.size());
        uint32_t crc = crc32_compute(e.data);
        uint32_t size = static_cast<uint32_t>(e.data.size());
        uint16_t name_len = static_cast<uint16_t>(e.name.size());

        append_u32(out, 0x04034b50u);
        append_u16(out, 20);
        append_u16(out, 0);
        append_u16(out, 0);
        append_u16(out, 0);
        append_u16(out, 0);
        append_u32(out, crc);
        append_u32(out, size);
        append_u32(out, size);
        append_u16(out, name_len);
        append_u16(out, 0);
        append_bytes(out, e.name.data(), e.name.size());
        append_bytes(out, e.data.data(), e.data.size());

        append_u32(central, 0x02014b50u);
        append_u16(central, (3u << 8) | 20u);
        append_u16(central, 20);
        append_u16(central, 0);
        append_u16(central, 0);
        append_u16(central, 0);
        append_u16(central, 0);
        append_u32(central, crc);
        append_u32(central, size);
        append_u32(central, size);
        append_u16(central, name_len);
        append_u16(central, 0);
        append_u16(central, 0);
        append_u16(central, 0);
        append_u16(central, 0);
        append_u32(central, 0100644u << 16);
        append_u32(central, offset);
        append_bytes(central, e.name.data(), e.name.size());
        count++;
    }

    uint32_t cd_offset = static_cast<uint32_t>(out.size());
    uint32_t cd_size = static_cast<uint32_t>(central.size());
    append_bytes(out, central.data(), central.size());

    append_u32(out, 0x06054b50u);
    append_u16(out, 0);
    append_u16(out, 0);
    append_u16(out, count);
    append_u16(out, count);
    append_u32(out, cd_size);
    append_u32(out, cd_offset);
    append_u16(out, 0);
    return out;
}

void pb_append_varint(std::vector<uint8_t> &buf, uint64_t val) {
    do {
        uint8_t byte = static_cast<uint8_t>(val & 0x7fu);
        val >>= 7;
        if (val != 0)
            byte |= 0x80u;
        buf.push_back(byte);
    } while (val != 0);
}

void pb_append_bytes_field(std::vector<uint8_t> &buf, uint32_t field_num, const std::vector<uint8_t> &val) {
    pb_append_varint(buf, (static_cast<uint64_t>(field_num) << 3) | 2u);
    pb_append_varint(buf, val.size());
    buf.insert(buf.end(), val.begin(), val.end());
}

KeyPtr generate_rsa_key(int bits = 2048) {
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> ctx(
        EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), EVP_PKEY_CTX_free);
    EVP_PKEY *raw = nullptr;
    if (!ctx || EVP_PKEY_keygen_init(ctx.get()) <= 0 ||
        EVP_PKEY_CTX_set_rsa_keygen_bits(ctx.get(), bits) <= 0 ||
        EVP_PKEY_keygen(ctx.get(), &raw) <= 0) {
        return KeyPtr(nullptr, EVP_PKEY_free);
    }
    return KeyPtr(raw, EVP_PKEY_free);
}

KeyPtr generate_ec_key() {
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> ctx(
        EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr), EVP_PKEY_CTX_free);
    EVP_PKEY *raw = nullptr;
    if (!ctx || EVP_PKEY_keygen_init(ctx.get()) <= 0 ||
        EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx.get(), NID_X9_62_prime256v1) <= 0 ||
        EVP_PKEY_keygen(ctx.get(), &raw) <= 0) {
        return KeyPtr(nullptr, EVP_PKEY_free);
    }
    return KeyPtr(raw, EVP_PKEY_free);
}

std::vector<uint8_t> export_spki(EVP_PKEY *pkey) {
    int len = i2d_PUBKEY(pkey, nullptr);
    if (len <= 0)
        return {};
    std::vector<uint8_t> der(static_cast<size_t>(len));
    unsigned char *p = der.data();
    if (i2d_PUBKEY(pkey, &p) != len)
        return {};
    return der;
}

std::vector<uint8_t> sha256_prefix16(const std::vector<uint8_t> &data) {
    uint8_t digest[EVP_MAX_MD_SIZE]{};
    unsigned int dlen = 0;
    EVP_Digest(data.data(), data.size(), digest, &dlen, EVP_sha256(), nullptr);
    return std::vector<uint8_t>(digest, digest + 16);
}

std::vector<uint8_t> sign_crx3_payload(EVP_PKEY *pkey,
                                       const std::vector<uint8_t> &signed_header_data,
                                       const std::vector<uint8_t> &zip_bytes) {
    static constexpr uint8_t kPrefix[16] = {
        'C', 'R', 'X', '3', ' ', 'S', 'i', 'g', 'n', 'e', 'd', 'D', 'a', 't', 'a', '\0'
    };
    uint32_t le_len = GUINT32_TO_LE(static_cast<uint32_t>(signed_header_data.size()));
    uint8_t len_bytes[4];
    std::memcpy(len_bytes, &le_len, sizeof(len_bytes));

    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    size_t sig_len = 0;
    if (!ctx ||
        EVP_DigestSignInit(ctx.get(), nullptr, EVP_sha256(), nullptr, pkey) != 1 ||
        EVP_DigestSignUpdate(ctx.get(), kPrefix, sizeof(kPrefix)) != 1 ||
        EVP_DigestSignUpdate(ctx.get(), len_bytes, sizeof(len_bytes)) != 1 ||
        EVP_DigestSignUpdate(ctx.get(), signed_header_data.data(), signed_header_data.size()) != 1 ||
        EVP_DigestSignUpdate(ctx.get(), zip_bytes.data(), zip_bytes.size()) != 1 ||
        EVP_DigestSignFinal(ctx.get(), nullptr, &sig_len) != 1) {
        return {};
    }
    std::vector<uint8_t> sig(sig_len);
    if (EVP_DigestSignFinal(ctx.get(), sig.data(), &sig_len) != 1)
        return {};
    sig.resize(sig_len);
    return sig;
}

struct ProofSpec {
    EVP_PKEY *key = nullptr;
    bool is_rsa = true;
};

std::vector<uint8_t> build_crx3_package(const std::vector<ProofSpec> &proofs,
                                        const std::vector<uint8_t> &crx_id,
                                        const std::vector<uint8_t> &zip_bytes,
                                        const std::vector<uint8_t> *custom_signed_header_data = nullptr,
                                        const std::vector<uint8_t> *verified_contents = nullptr) {
    std::vector<uint8_t> signed_header_data;
    if (custom_signed_header_data) {
        signed_header_data = *custom_signed_header_data;
    } else {
        pb_append_bytes_field(signed_header_data, 1, crx_id);
    }

    std::vector<uint8_t> header_pb;
    for (const ProofSpec &spec : proofs) {
        std::vector<uint8_t> spki = export_spki(spec.key);
        std::vector<uint8_t> sig = sign_crx3_payload(spec.key, signed_header_data, zip_bytes);
        std::vector<uint8_t> proof_pb;
        pb_append_bytes_field(proof_pb, 1, spki);
        pb_append_bytes_field(proof_pb, 2, sig);
        pb_append_bytes_field(header_pb, spec.is_rsa ? 2u : 3u, proof_pb);
    }
    if (verified_contents)
        pb_append_bytes_field(header_pb, 4, *verified_contents);
    pb_append_bytes_field(header_pb, 10000, signed_header_data);

    std::vector<uint8_t> crx;
    append_bytes(crx, "Cr24", 4);
    append_u32(crx, 3);
    append_u32(crx, static_cast<uint32_t>(header_pb.size()));
    crx.insert(crx.end(), header_pb.begin(), header_pb.end());
    crx.insert(crx.end(), zip_bytes.begin(), zip_bytes.end());
    return crx;
}

void write_bytes_file(const fs::path &path, const std::vector<uint8_t> &bytes) {
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    check(f.good(), "write test CRX3 file");
}

void test_id_mapping() {
    uint8_t zeros[16]{};
    check(crx3_id_to_extension_id(zeros) == std::string(32, 'a'), "all-zero crx_id maps to 32 'a's");

    uint8_t ff[16];
    std::memset(ff, 0xff, sizeof(ff));
    check(crx3_id_to_extension_id(ff) == std::string(32, 'p'), "all-0xff crx_id maps to 32 'p's");

    uint8_t seq[16] = {
        0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef,
        0x10, 0x32, 0x54, 0x76, 0x98, 0xba, 0xdc, 0xfe
    };
    check(crx3_id_to_extension_id(seq) == "abcdefghijklmnopbadcfehgjilknmpo",
          "nibble mapping 0-f -> a-p matches Chrome extension ID encoding");
}

void test_valid_crx3_packages(const fs::path &base) {
    KeyPtr rsa_key = generate_rsa_key(2048);
    KeyPtr ec_key = generate_ec_key();
    check(rsa_key != nullptr && ec_key != nullptr, "generate RSA-2048 and EC P-256 keys");

    std::vector<uint8_t> zip_bytes = build_zip_bytes({
        {"manifest.json", R"({"manifest_version":3,"name":"SignedExt","version":"1.0"})"},
        {"content.js", "console.log('verified');"},
    });

    // 1. Valid RSA-2048 CRX3 (with optional verified_contents field 4)
    std::vector<uint8_t> rsa_spki = export_spki(rsa_key.get());
    std::vector<uint8_t> rsa_id_bytes = sha256_prefix16(rsa_spki);
    std::string expected_rsa_id = crx3_id_to_extension_id(rsa_id_bytes.data());
    std::vector<uint8_t> dummy_vc = {1, 2, 3, 4};
    std::vector<uint8_t> rsa_crx = build_crx3_package(
        {{rsa_key.get(), true}}, rsa_id_bytes, zip_bytes, nullptr, &dummy_vc);

    Crx3VerificationResult res;
    std::string err;
    check(verify_crx3_bytes(rsa_crx.data(), rsa_crx.size(), res, err), "verify valid RSA CRX3 bytes");
    check(res.verified && res.extension_id == expected_rsa_id && res.key_algorithm == "RSA-SHA256" &&
              res.proof_count == 1,
          "RSA CRX3 result fields and derived extension ID match");

    fs::path rsa_path = base / "rsa-valid.crx";
    write_bytes_file(rsa_path, rsa_crx);
    Crx3VerificationResult file_res;
    check(verify_crx3_file(rsa_path.c_str(), file_res, err), "verify valid RSA CRX3 file");
    check(file_res.extension_id == expected_rsa_id, "RSA file verification returns matching ID");

    fs::path rsa_dest = base / "out-rsa";
    ExtensionPackageInfo pkg_info;
    check(extract_extension_zip(rsa_path.c_str(), rsa_dest.c_str(), err, &pkg_info),
          "extract valid RSA CRX3 package");
    check(pkg_info.is_crx3 && pkg_info.signature_verified &&
              pkg_info.extension_id == expected_rsa_id && pkg_info.key_algorithm == "RSA-SHA256",
          "RSA extraction populates ExtensionPackageInfo");
    check(fs::is_regular_file(rsa_dest / "manifest.json") && fs::is_regular_file(rsa_dest / "content.js"),
          "RSA CRX3 files extracted");

    // 2. Valid ECDSA P-256 CRX3
    std::vector<uint8_t> ec_spki = export_spki(ec_key.get());
    std::vector<uint8_t> ec_id_bytes = sha256_prefix16(ec_spki);
    std::string expected_ec_id = crx3_id_to_extension_id(ec_id_bytes.data());
    std::vector<uint8_t> ec_crx = build_crx3_package({{ec_key.get(), false}}, ec_id_bytes, zip_bytes);

    fs::path ec_path = base / "ec-valid.crx";
    write_bytes_file(ec_path, ec_crx);
    fs::path ec_dest = base / "out-ec";
    check(extract_extension_zip(ec_path.c_str(), ec_dest.c_str(), err, &pkg_info),
          "extract valid ECDSA CRX3 package");
    check(pkg_info.is_crx3 && pkg_info.signature_verified &&
              pkg_info.extension_id == expected_ec_id && pkg_info.key_algorithm == "ECDSA-SHA256",
          "ECDSA extraction populates ExtensionPackageInfo");

    // 3. Valid multi-proof CRX3 (publisher RSA + co-signing ECDSA)
    std::vector<uint8_t> multi_crx = build_crx3_package(
        {{rsa_key.get(), true}, {ec_key.get(), false}}, rsa_id_bytes, zip_bytes);
    check(verify_crx3_bytes(multi_crx.data(), multi_crx.size(), res, err) &&
              res.extension_id == expected_rsa_id && res.proof_count == 2 &&
              res.key_algorithm == "RSA-SHA256",
          "multi-proof CRX3 verifies both proofs and matches publisher crx_id");

    // 4. Renamed valid CRX3 with .zip suffix is still detected as CRX3 via Cr24 magic
    fs::path renamed_valid = base / "disguised.zip";
    write_bytes_file(renamed_valid, ec_crx);
    fs::path renamed_dest = base / "out-renamed";
    check(extract_extension_zip(renamed_valid.c_str(), renamed_dest.c_str(), err, &pkg_info) &&
              pkg_info.is_crx3 && pkg_info.signature_verified && pkg_info.extension_id == expected_ec_id,
          "CRX3 renamed to .zip is still detected and verified");
}

void test_tamper_and_mismatch_rejections(const fs::path &base) {
    KeyPtr rsa_key = generate_rsa_key(2048);
    KeyPtr other_rsa = generate_rsa_key(2048);
    KeyPtr ec_key = generate_ec_key();
    std::vector<uint8_t> zip_bytes = build_zip_bytes({
        {"manifest.json", R"({"manifest_version":3,"name":"SignedExt","version":"1.0"})"},
    });
    std::vector<uint8_t> rsa_id = sha256_prefix16(export_spki(rsa_key.get()));
    std::vector<uint8_t> ec_id = sha256_prefix16(export_spki(ec_key.get()));

    std::vector<uint8_t> valid_rsa = build_crx3_package({{rsa_key.get(), true}}, rsa_id, zip_bytes);
    std::vector<uint8_t> valid_ec = build_crx3_package({{ec_key.get(), false}}, ec_id, zip_bytes);
    Crx3VerificationResult res;
    std::string err;

    // 1. Tampered ZIP payload
    {
        std::vector<uint8_t> tampered = valid_rsa;
        tampered[tampered.size() - 5] ^= 0x01u;
        fs::path p = base / "tampered-zip.crx";
        fs::path dest = base / "dest-tampered-zip";
        write_bytes_file(p, tampered);
        check(!extract_extension_zip(p.c_str(), dest.c_str(), err), "reject tampered ZIP payload");
        check(!fs::exists(dest), "tampered CRX3 leaves no extraction directory");
    }

    // 2. Tampered header byte (signed_header_data / signature)
    {
        std::vector<uint8_t> tampered = valid_rsa;
        tampered[tampered.size() - zip_bytes.size() - 1] ^= 0x01u;
        fs::path p = base / "tampered-header.crx";
        fs::path dest = base / "dest-tampered-header";
        write_bytes_file(p, tampered);
        check(!extract_extension_zip(p.c_str(), dest.c_str(), err), "reject tampered signed_header_data");
        check(!fs::exists(dest), "tampered header leaves no extraction directory");
    }

    // 3. Tampered RSA signature
    {
        std::vector<uint8_t> tampered = valid_rsa;
        // Corrupt a byte inside the RSA signature (earlier in header protobuf)
        tampered[12 + 300] ^= 0x55u;
        check(!verify_crx3_bytes(tampered.data(), tampered.size(), res, err), "reject tampered RSA signature");
    }

    // 4. Tampered ECDSA signature
    {
        std::vector<uint8_t> tampered = valid_ec;
        size_t ec_sig_pos = 12 + export_spki(ec_key.get()).size() + 20;
        tampered[ec_sig_pos] ^= 0x55u;
        check(!verify_crx3_bytes(tampered.data(), tampered.size(), res, err), "reject tampered ECDSA signature");
    }

    // 5. Renamed bad CRX3 with .zip suffix cannot bypass verification
    {
        std::vector<uint8_t> tampered = valid_rsa;
        tampered.back() ^= 0xffu;
        fs::path p = base / "bad-disguised.zip";
        fs::path dest = base / "dest-bad-disguised";
        write_bytes_file(p, tampered);
        check(!extract_extension_zip(p.c_str(), dest.c_str(), err), "reject tampered CRX3 renamed to .zip");
        check(!fs::exists(dest), "rejected renamed CRX3 leaves no extraction directory");
    }

    // 6. Mismatched crx_id (signed with rsa_key, but crx_id belongs to other_rsa)
    {
        std::vector<uint8_t> wrong_id = sha256_prefix16(export_spki(other_rsa.get()));
        std::vector<uint8_t> mismatched = build_crx3_package({{rsa_key.get(), true}}, wrong_id, zip_bytes);
        check(!verify_crx3_bytes(mismatched.data(), mismatched.size(), res, err),
              "reject valid signature with mismatched crx_id");
    }

    // 7. Wrong-length crx_id (15 bytes and 17 bytes)
    for (size_t bad_len : {size_t{15}, size_t{17}}) {
        std::vector<uint8_t> bad_id(bad_len, 0x11);
        std::vector<uint8_t> bad_sd;
        pb_append_bytes_field(bad_sd, 1, bad_id);
        std::vector<uint8_t> pkg = build_crx3_package({{rsa_key.get(), true}}, rsa_id, zip_bytes, &bad_sd);
        check(!verify_crx3_bytes(pkg.data(), pkg.size(), res, err), "reject wrong-length crx_id");
    }

    // 8. Duplicate proof with same public key
    {
        std::vector<uint8_t> dup = build_crx3_package(
            {{rsa_key.get(), true}, {rsa_key.get(), true}}, rsa_id, zip_bytes);
        check(!verify_crx3_bytes(dup.data(), dup.size(), res, err), "reject duplicate public key proofs");
    }

    // 9. Conflicting/invalid second proof alongside valid publisher proof
    {
        std::vector<uint8_t> valid_spki = export_spki(rsa_key.get());
        std::vector<uint8_t> bad_spki = export_spki(ec_key.get());
        std::vector<uint8_t> sd;
        pb_append_bytes_field(sd, 1, rsa_id);

        std::vector<uint8_t> p1;
        pb_append_bytes_field(p1, 1, valid_spki);
        pb_append_bytes_field(p1, 2, sign_crx3_payload(rsa_key.get(), sd, zip_bytes));

        std::vector<uint8_t> bad_sig = sign_crx3_payload(ec_key.get(), sd, zip_bytes);
        bad_sig[bad_sig.size() - 1] ^= 0xffu;
        std::vector<uint8_t> p2;
        pb_append_bytes_field(p2, 1, bad_spki);
        pb_append_bytes_field(p2, 2, bad_sig);

        std::vector<uint8_t> hdr;
        pb_append_bytes_field(hdr, 2, p1);
        pb_append_bytes_field(hdr, 3, p2);
        pb_append_bytes_field(hdr, 10000, sd);

        std::vector<uint8_t> crx;
        append_bytes(crx, "Cr24", 4);
        append_u32(crx, 3);
        append_u32(crx, static_cast<uint32_t>(hdr.size()));
        crx.insert(crx.end(), hdr.begin(), hdr.end());
        crx.insert(crx.end(), zip_bytes.begin(), zip_bytes.end());
        check(!verify_crx3_bytes(crx.data(), crx.size(), res, err),
              "reject package when any secondary proof fails verification");
    }

    // 10. Algorithm mismatch (EC key placed in sha256_with_rsa field 2)
    {
        std::vector<uint8_t> wrong_field = build_crx3_package({{ec_key.get(), true}}, ec_id, zip_bytes);
        check(!verify_crx3_bytes(wrong_field.data(), wrong_field.size(), res, err),
              "reject EC key placed in sha256_with_rsa field");
    }

    // 11. Signed CRX3 containing unsafe ZIP path traversal
    {
        std::vector<uint8_t> evil_zip = build_zip_bytes({
            {"manifest.json", "{}"},
            {"../escape.txt", "evil"},
        });
        std::vector<uint8_t> evil_crx = build_crx3_package({{ec_key.get(), false}}, ec_id, evil_zip);
        fs::path p = base / "evil-zip.crx";
        fs::path dest = base / "dest-evil";
        write_bytes_file(p, evil_crx);
        check(!extract_extension_zip(p.c_str(), dest.c_str(), err),
              "reject signed CRX3 with ZIP path traversal");
        check(!fs::exists(base / "escape.txt") && !fs::exists(dest),
              "rejected signed CRX3 leaves no escaped or staged files");
    }
}

void test_malformed_headers_and_framing() {
    KeyPtr ec_key = generate_ec_key();
    std::vector<uint8_t> ec_spki = export_spki(ec_key.get());
    std::vector<uint8_t> ec_id = sha256_prefix16(ec_spki);
    std::vector<uint8_t> zip_bytes = build_zip_bytes({{"manifest.json", "{}"}});
    std::vector<uint8_t> sd;
    pb_append_bytes_field(sd, 1, ec_id);
    std::vector<uint8_t> sig = sign_crx3_payload(ec_key.get(), sd, zip_bytes);

    auto wrap_header = [&](const std::vector<uint8_t> &hdr, const std::vector<uint8_t> &payload) {
        std::vector<uint8_t> crx;
        append_bytes(crx, "Cr24", 4);
        append_u32(crx, 3);
        append_u32(crx, static_cast<uint32_t>(hdr.size()));
        crx.insert(crx.end(), hdr.begin(), hdr.end());
        crx.insert(crx.end(), payload.begin(), payload.end());
        return crx;
    };

    Crx3VerificationResult res;
    std::string err;

    // 1. Missing signed_header_data
    {
        std::vector<uint8_t> proof;
        pb_append_bytes_field(proof, 1, ec_spki);
        pb_append_bytes_field(proof, 2, sig);
        std::vector<uint8_t> hdr;
        pb_append_bytes_field(hdr, 3, proof);
        auto crx = wrap_header(hdr, zip_bytes);
        check(!verify_crx3_bytes(crx.data(), crx.size(), res, err), "reject missing signed_header_data");
    }

    // 2. Duplicate signed_header_data
    {
        std::vector<uint8_t> proof;
        pb_append_bytes_field(proof, 1, ec_spki);
        pb_append_bytes_field(proof, 2, sig);
        std::vector<uint8_t> hdr;
        pb_append_bytes_field(hdr, 3, proof);
        pb_append_bytes_field(hdr, 10000, sd);
        pb_append_bytes_field(hdr, 10000, sd);
        auto crx = wrap_header(hdr, zip_bytes);
        check(!verify_crx3_bytes(crx.data(), crx.size(), res, err), "reject duplicate signed_header_data");
    }

    // 3. Zero proofs
    {
        std::vector<uint8_t> hdr;
        pb_append_bytes_field(hdr, 10000, sd);
        auto crx = wrap_header(hdr, zip_bytes);
        check(!verify_crx3_bytes(crx.data(), crx.size(), res, err), "reject CRX3 header with zero proofs");
    }

    // 4. Unknown field in CrxFileHeader
    {
        std::vector<uint8_t> proof;
        pb_append_bytes_field(proof, 1, ec_spki);
        pb_append_bytes_field(proof, 2, sig);
        std::vector<uint8_t> hdr;
        pb_append_bytes_field(hdr, 3, proof);
        pb_append_bytes_field(hdr, 99, {1, 2, 3});
        pb_append_bytes_field(hdr, 10000, sd);
        auto crx = wrap_header(hdr, zip_bytes);
        check(!verify_crx3_bytes(crx.data(), crx.size(), res, err), "reject unknown field in CrxFileHeader");
    }

    // 5. Unsupported wire type (varint field 2)
    {
        std::vector<uint8_t> hdr;
        pb_append_varint(hdr, (2u << 3) | 0u);
        pb_append_varint(hdr, 42u);
        pb_append_bytes_field(hdr, 10000, sd);
        auto crx = wrap_header(hdr, zip_bytes);
        check(!verify_crx3_bytes(crx.data(), crx.size(), res, err), "reject unsupported wire type in header");
    }

    // 6. Truncated protobuf length inside header
    {
        std::vector<uint8_t> hdr = {0x1a, 0x7f, 0x01, 0x02}; // field 3, len 127, only 2 bytes follow
        auto crx = wrap_header(hdr, zip_bytes);
        check(!verify_crx3_bytes(crx.data(), crx.size(), res, err), "reject truncated protobuf field");
    }

    // 7. Framing errors: short buffer, bad magic, version != 3, zero header len, oversized header len
    check(!verify_crx3_bytes(reinterpret_cast<const uint8_t *>("Cr24\x03\0\0\0"), 8, res, err),
          "reject short CRX3 buffer");
    check(!verify_crx3_bytes(reinterpret_cast<const uint8_t *>("PK\x03\x04\x03\0\0\0\x01\0\0\0PK\x03\x04"), 16, res, err),
          "reject wrong magic");
    check(!verify_crx3_bytes(reinterpret_cast<const uint8_t *>("Cr24\x02\0\0\0\x04\0\0\0xxxxPK\x03\x04"), 20, res, err),
          "reject CRX2 version");
    check(!verify_crx3_bytes(reinterpret_cast<const uint8_t *>("Cr24\x03\0\0\0\0\0\0\0PK\x03\x04"), 16, res, err),
          "reject zero CRX3 header length");
    check(!verify_crx3_bytes(reinterpret_cast<const uint8_t *>("Cr24\x03\0\0\0\xff\xff\xff\xffPK\x03\x04"), 16, res, err),
          "reject overflow/oversized CRX3 header length");

    // 8. Oversized header length > 1 MiB even if file is large enough
    {
        std::vector<uint8_t> big(12 + (1024 * 1024 + 16) + 16, 0);
        std::memcpy(big.data(), "Cr24", 4);
        uint32_t ver = GUINT32_TO_LE(3);
        uint32_t hlen = GUINT32_TO_LE(1024 * 1024 + 16);
        std::memcpy(big.data() + 4, &ver, 4);
        std::memcpy(big.data() + 8, &hlen, 4);
        std::memcpy(big.data() + 12 + 1024 * 1024 + 16, "PK\x03\x04", 4);
        check(!verify_crx3_bytes(big.data(), big.size(), res, err), "reject > 1 MiB CRX3 header");
    }
}

} // namespace

int main() {
    g_autofree gchar *tmp = g_dir_make_tmp("kite-crx3-unit-XXXXXX", nullptr);
    check(tmp != nullptr, "create temp dir for CRX3 tests");
    fs::path base(tmp ? tmp : "/tmp");

    test_id_mapping();
    test_valid_crx3_packages(base);
    test_tamper_and_mismatch_rejections(base);
    test_malformed_headers_and_framing();

    std::error_code ec;
    fs::remove_all(base, ec);

    if (failures) {
        std::fprintf(stderr, "%d CRX3 test(s) failed\n", failures);
        return 1;
    }
    std::printf("CRX3 verification tests passed\n");
    return 0;
}

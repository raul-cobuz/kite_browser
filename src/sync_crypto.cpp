#include "sync_crypto.h"

#include <sodium.h>

namespace {
// Version 1 fixes the Argon2id parameters. The header, salt and nonce
// are authenticated alongside the ciphertext.
constexpr char magic[] = "KITE-SYNC-1\n";
constexpr size_t salt_offset = sizeof(magic) - 1;
constexpr size_t nonce_offset = salt_offset + crypto_pwhash_SALTBYTES;
constexpr size_t header_size = nonce_offset + crypto_aead_xchacha20poly1305_ietf_NPUBBYTES;
constexpr size_t tag_size = crypto_aead_xchacha20poly1305_ietf_ABYTES;

struct Key {
    unsigned char data[crypto_aead_xchacha20poly1305_ietf_KEYBYTES];
    ~Key() { sodium_memzero(data, sizeof data); }

    bool derive(const char *password, const unsigned char *header, std::string &error) {
        if (!password || !*password) {
            error = "Enter the sync passphrase.";
            return false;
        }
        if (crypto_pwhash(data, sizeof data, password, std::char_traits<char>::length(password),
                          header + salt_offset, 3, 64 * 1024 * 1024, crypto_pwhash_ALG_ARGON2ID13) != 0) {
            error = "Could not allocate memory for the sync key.";
            return false;
        }
        return true;
    }
};
}

bool encrypted_payload(const std::string &bytes) {
    return bytes.rfind(magic, 0) == 0;
}

bool encrypt_sync(std::string &bytes, const char *password, std::string &error) {
    if (sodium_init() < 0) {
        error = "Could not initialize encryption.";
        return false;
    }
    std::string output(magic);
    output.resize(header_size + bytes.size() + tag_size);
    auto *header = reinterpret_cast<unsigned char *>(output.data());
    randombytes_buf(header + salt_offset, header_size - salt_offset);
    Key key;
    if (!key.derive(password, header, error))
        return false;
    if (crypto_aead_xchacha20poly1305_ietf_encrypt(header + header_size, nullptr,
            reinterpret_cast<const unsigned char *>(bytes.data()), bytes.size(), header, header_size,
            nullptr, header + nonce_offset, key.data) != 0) {
        error = "Could not encrypt sync data.";
        return false;
    }
    sodium_memzero(bytes.data(), bytes.size());
    bytes.swap(output);
    return true;
}

bool decrypt_sync(std::string &bytes, const char *password, std::string &error) {
    if (sodium_init() < 0 || !encrypted_payload(bytes) || bytes.size() < header_size + tag_size) {
        error = "Invalid encrypted sync file.";
        return false;
    }
    auto *header = reinterpret_cast<const unsigned char *>(bytes.data());
    Key key;
    if (!key.derive(password, header, error))
        return false;
    std::string output(bytes.size() - header_size - tag_size, '\0');
    if (crypto_aead_xchacha20poly1305_ietf_decrypt(reinterpret_cast<unsigned char *>(output.data()), nullptr,
            nullptr, header + header_size, bytes.size() - header_size, header, header_size,
            header + nonce_offset, key.data) != 0) {
        error = "Incorrect passphrase or damaged sync file.";
        return false;
    }
    bytes.swap(output);
    return true;
}

#include "hw/board/wifi_network.h"

#include "crypto/crypto.h"

namespace vitaemu {

// PBKDF2 with HMAC-SHA1, 4096 rounds, 32 bytes
Bytes WifiNetwork::master_key(const std::string& password) {
    const Bytes key(password.begin(), password.end());
    const HashState begun = hmac_begin(HashKind::Sha1, key);
    Bytes out;
    for (std::uint8_t block = 1; block <= 2; block++) {
        Bytes last(kName.begin(), kName.end());
        last.insert(last.end(), {0, 0, 0, block});
        Bytes sum(20);
        for (unsigned round = 0; round < 4096; round++) {
            last = hmac_end(HashKind::Sha1, begun, key, last);
            for (std::size_t at = 0; at < sum.size(); at++)
                sum[at] ^= last[at];
        }
        out.insert(out.end(), sum.begin(), sum.end());
    }
    out.resize(32);
    return out;
}

}  // namespace vitaemu

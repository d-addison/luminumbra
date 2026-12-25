#include "HostSecret.h"

#include "PrivateKeyFile.h"
#include "luminumbra_common/net/SessionProof.h"

namespace Luminumbra::Server {

bool OpenHostSecret(const std::filesystem::path& file,
                    Net::SessionCredential& secret,
                    std::string& error) {
    const auto name = file.filename().string();
    auto found = ReadPrivateFile(file, secret);
    if (found == PrivateFileRead::Missing) {
        auto made = Net::TryMakeSessionSecret();
        if (!made) {
            error = "The computer gave no random bytes for the host key " + name;
            return false;
        }
        const auto created = CreatePrivateFile(file, *made);
        if (created == PrivateFileCreate::Ok)
            secret = *made;
        Net::WipeSecret(*made);
        if (created == PrivateFileCreate::Ok)
            return true;
        if (created == PrivateFileCreate::Failed) {
            error = "The host key " + name + " cannot be written";
            return false;
        }
        // Two first runs at once use the key of the faster one.
        found = ReadPrivateFile(file, secret);
    }
    if (found == PrivateFileRead::Ok)
        return true;
    error = "The host key " + name +
            " cannot be read. Remove it to host again. Players of your worlds then return "
            "as new players";
    return false;
}

} // namespace Luminumbra::Server

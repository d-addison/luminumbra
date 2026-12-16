#include "KitLoader.h"
#include "luminumbra_common/authoring/PrefabDigest.h"

#include <fstream>
#include <iostream>
#include <string_view>

// One immutable member in, one JSON result out. No path in the member is opened.
int main(int argc, char** argv) try {
    using namespace Luminumbra::Kit;
    if (argc != 3)
        return 2;
    std::string_view mode(argv[1]);
    std::ifstream file(argv[2], std::ios::ate | std::ios::binary);
    const auto size = file.tellg();
    if (!file || size < 0)
        return 2;
    Require(size <= (mode == "manifest" || mode == "rig" ? 1048576 : 268435456), "file.limit");
    std::vector<std::uint8_t> data(static_cast<std::size_t>(size));
    file.seekg(0);
    file.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
    if (!file || file.peek() != std::char_traits<char>::eof())
        return 2;
    Json record;
    if (mode == "manifest")
        record = LoadManifest(data);
    else if (mode == "rig")
        record = LoadRig(data);
    else if (mode == "ordinary" || mode == "static_morph")
        record = LoadPiece(data, mode == "static_morph").Readback();
    else
        return 2;
    std::cout << Json{{"sha256", Luminumbra::Authoring::Detail::Sha256(data)},
                      {"record", std::move(record)}}
                     .dump()
              << '\n';
    return 0;
} catch (const Luminumbra::Kit::Refusal& e) {
    std::cout << Luminumbra::Kit::Json{{"rule_id", e.rule}, {"location", e.location}}.dump()
              << '\n';
    return 1;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 2;
}

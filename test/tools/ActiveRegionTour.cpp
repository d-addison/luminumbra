#include "../support/ActiveRegionTour.h"

#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>
#include <vector>

namespace {
int RunActiveRegionTour(int argc, const char* const* argv) {
    try {
        const auto options = Luminumbra::TestSupport::ParseActiveRegionTourOptions(argc, argv);
        Luminumbra::TestSupport::ActiveRegionTour driver(options.workers);
        const auto packet = driver.Capture(options.save_directory);
        Luminumbra::TestSupport::WriteActiveRegionTour(options.output, packet);
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    // Preserve native UTF-16 destinations through the shared UTF-8 option parser.
    if (argc != 7) {
        return RunActiveRegionTour(0, nullptr);
    }
    try {
        std::vector<std::string> arguments;
        std::vector<const char*> pointers;
        arguments.reserve(7);
        pointers.reserve(7);
        for (int index = 0; index < argc; ++index) {
            arguments.push_back(
                Luminumbra::Filesystem::GenericPathString(std::filesystem::path(argv[index])));
        }
        for (const auto& argument : arguments) {
            pointers.push_back(argument.c_str());
        }
        return RunActiveRegionTour(argc, pointers.data());
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
#else
int main(int argc, char** argv) {
    return RunActiveRegionTour(argc, argv);
}
#endif

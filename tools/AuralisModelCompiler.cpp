#include "AuralisPackage.h"

#include <filesystem>
#include <iostream>
#include <string>

namespace {

void PrintUsage(const char* executable) {
    std::cerr
        << "Usage: " << executable
        << " <checkpoint.pth> <destination.auralis> [retrieval.index]\n"
        << "The compiler uses Auralis' restricted pickle VM; it never imports "
           "Python or executes checkpoint callables.\n";
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 3 && argc != 4) {
        PrintUsage(argc > 0 ? argv[0] : "AuralisModelCompiler");
        return 2;
    }

    const std::filesystem::path checkpoint = argv[1];
    const std::filesystem::path destination = argv[2];
    const std::filesystem::path index = argc == 4
        ? std::filesystem::path(argv[3])
        : std::filesystem::path{};

    auralis::AuralisPackageCompiler compiler;
    auralis::RVCModelInfo info;
    std::string error;
    if (!compiler.Compile(
            checkpoint, index, destination, &info, &error)) {
        std::cerr << "Auralis model compilation failed: " << error << '\n';
        return 1;
    }
    auralis::AuralisPackageIndex package;
    if (!auralis::AuralisPackageReader{}.Open(
            destination, &package, &error)) {
        std::cerr << "Auralis package verification failed: " << error << '\n';
        return 1;
    }
    info = package.model;

    std::cout << "package=" << destination << '\n'
              << "name=" << info.name << '\n'
              << "rvc_version=" << info.version << '\n'
              << "sample_rate=" << info.sampleRate << '\n'
              << "content_dimensions=" << info.contentDimensions << '\n'
              << "uses_f0=" << (info.usesF0 ? "yes" : "no") << '\n'
              << "retrieval_index="
              << (info.hasRetrievalIndex ? "yes" : "no") << '\n'
              << "tensors=" << info.tensors.size() << '\n'
              << "tensor_bytes=" << package.tensorBytes << '\n'
              << "native_package_verified=yes\n"
              << "source_pickle_executed=no\n";
    return 0;
}

// runs a fuzz target without libFuzzer, so every compiler and every
// sanitizer preset exercises it as an ordinary test. arguments are input
// files or directories of them; "--mutate N" also runs N mutated copies of
// those inputs (bit flips, byte changes, insertions, truncations, splices)
// from a fixed seed, which reaches further than the corpus alone without
// making the test flaky.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <string_view>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size);

namespace {

using Bytes = std::vector<std::uint8_t>;

Bytes read_file(const std::filesystem::path& path)
{
    std::ifstream     f{ path, std::ios::binary };
    const std::string s{ std::istreambuf_iterator<char>{ f }, std::istreambuf_iterator<char>{} };
    Bytes             out(s.size());
    std::transform(s.begin(), s.end(), out.begin(), [](char c) { return static_cast<std::uint8_t>(c); });
    return out;
}

std::size_t below(std::mt19937& rng, std::size_t n)
{
    return n == 0 ? 0 : std::uniform_int_distribution<std::size_t>{ 0, n - 1 }(rng);
}

auto at(Bytes& b, std::size_t i) { return b.begin() + static_cast<std::ptrdiff_t>(i); }

Bytes mutate(Bytes b, std::mt19937& rng, const std::vector<Bytes>& pool)
{
    const std::size_t edits = 1 + below(rng, 8);
    for (std::size_t e = 0; e < edits; ++e)
    {
        switch (below(rng, 5))
        {
        case 0: // flip a bit
            if (!b.empty())
            {
                const std::size_t i = below(rng, b.size());
                b[i]                = static_cast<std::uint8_t>(b[i] ^ (1u << below(rng, 8)));
            }
            break;
        case 1: // replace a byte
            if (!b.empty()) b[below(rng, b.size())] = static_cast<std::uint8_t>(rng());
            break;
        case 2: // insert a byte
            b.insert(at(b, below(rng, b.size() + 1)), static_cast<std::uint8_t>(rng()));
            break;
        case 3: // truncate
            if (!b.empty()) b.resize(below(rng, b.size()));
            break;
        default: // splice in a piece of another input
            if (const Bytes& other = pool[below(rng, pool.size())]; !other.empty())
            {
                const std::size_t from = below(rng, other.size());
                const std::size_t len  = std::min(other.size() - from, 1 + below(rng, 64));
                const auto        src  = other.begin() + static_cast<std::ptrdiff_t>(from);
                b.insert(at(b, below(rng, b.size() + 1)), src, src + static_cast<std::ptrdiff_t>(len));
            }
            break;
        }
    }
    return b;
}

} // namespace

int main(int argc, char** argv)
{
    std::size_t        mutations = 0;
    std::vector<Bytes> inputs;

    for (int i = 1; i < argc; ++i)
    {
        const std::string_view arg{ argv[i] };
        if (arg == "--mutate" && i + 1 < argc)
        {
            mutations = std::strtoull(argv[++i], nullptr, 10);
            continue;
        }
        const std::filesystem::path path{ arg };
        if (std::filesystem::is_directory(path))
        {
            std::vector<std::filesystem::path> files;
            for (const auto& entry : std::filesystem::directory_iterator{ path })
                if (entry.is_regular_file()) files.push_back(entry.path());
            std::sort(files.begin(), files.end()); // the same order on every machine
            for (const auto& f : files) inputs.push_back(read_file(f));
        }
        else if (std::filesystem::is_regular_file(path))
            inputs.push_back(read_file(path));
        else
        {
            std::fprintf(stderr, "no such input: %s\n", argv[i]);
            return 2;
        }
    }
    if (inputs.empty()) inputs.emplace_back(); // mutations need something to start from

    for (const Bytes& in : inputs) LLVMFuzzerTestOneInput(in.data(), in.size());

    std::mt19937 rng{ 20261206 };
    for (std::size_t i = 0; i < mutations; ++i)
    {
        const Bytes b = mutate(inputs[below(rng, inputs.size())], rng, inputs);
        LLVMFuzzerTestOneInput(b.data(), b.size());
    }

    std::printf("ran %zu inputs and %zu mutations\n", inputs.size(), mutations);
    return 0;
}

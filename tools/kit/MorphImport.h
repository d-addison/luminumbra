#pragma once
#include <cstdint>
#include <span>
#include <vector>

// The file compiler and offline kit loader consume the same immutable GLB bytes.
bool CompileStaticMorph(std::span<const std::uint8_t> bytes, std::vector<std::uint8_t>& encoded);

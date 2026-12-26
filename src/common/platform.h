// ============================================================================
// Module: common/platform.h
// Role:   Cross-platform OS helpers for process RSS / peak memory sampling and
//         checked text-file writes (`finish_output`, `write_text_file`).
// ============================================================================

#ifndef PTPN_COMMON_PLATFORM_H
#define PTPN_COMMON_PLATFORM_H

#include <cstddef>
#include <fstream>
#include <string>
#include <string_view>

namespace ptpn
{

// Resident working-set / RSS memory usage of the current process in MiB.
std::size_t get_memory_usage_mb();

// Peak resident / working-set memory usage of the current process in KiB.
std::size_t get_peak_memory_usage_kb();

// Flushes buffered output and closes the stream, returning false if any write,
// flush, or close error occurred.
bool finish_output(std::ofstream &out);

// Writes `contents` atomically/checked to `path`. Returns false on open, write,
// flush, or close failure.
bool write_text_file(const std::string &path, std::string_view contents);

} // namespace ptpn

#endif // PTPN_COMMON_PLATFORM_H

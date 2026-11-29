#ifndef EXPORT_TDG_MERMAID_H
#define EXPORT_TDG_MERMAID_H

#include <string>

namespace tdg {
class TDG;
}

namespace tdg {

// Renders the TDG as a deterministic Mermaid flowchart (`flowchart LR`).
std::string to_mermaid_string(const TDG& tdg);

// Writes the Mermaid flowchart export. Returns false when the file cannot be
// opened, written, flushed, or closed.
bool export_to_mermaid(const TDG& tdg, const std::string& output_path);

}  // namespace tdg

#endif  // EXPORT_TDG_MERMAID_H

#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Direct-memory DataModel scan used by the Explorer tab. Reads the instance
// tree through the client's own structs on a worker thread; never touches the
// Lua VM, so it cannot stall the scheduler or the render thread.
struct explorer_scan_node_t
{
    int parent = -1; // index into the emitted node list, -1 for the root
    std::string name;
    std::string class_name;
    uint64_t address = 0;
};

struct explorer_scan_result_t
{
    std::vector<explorer_scan_node_t> nodes; // preorder, parent always before child
    bool ok = false;
    bool truncated = false;
    uint64_t build_ms = 0;
    int name_kind = -1; // 0 = inline string, 1 = pointer to string, 2 = container + offset
    uint64_t name_offset = 0;
};

// maxNodes bounds the traversal; the DataModel root is node 0 when ok is true.
explorer_scan_result_t explorer_scan_datamodel(size_t maxNodes);

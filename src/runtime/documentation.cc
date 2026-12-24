#include "runtime/documentation.hpp"
namespace nebula::runtime {
namespace {
struct DocumentationEntry {
    const char* topic;
    const char* source;
    const char* content;
};
#include "bundled_documentation.hpp"
} // namespace
nebula::Json documentation_index() {
    auto topics = nebula::Json::array();
    for (const auto& doc : kDocumentation)
        topics.push_back({{"topic", doc.topic}, {"source", doc.source}});
    return {
        {"source", "bundled in this executable"},
        {"topics", topics},
        {"read", "Call inspect_configuration with documentation set to one listed topic; no checkout or filesystem access needed."}};
}
nebula::Json read_documentation(const std::string& topic) {
    for (const auto& doc : kDocumentation)
        if (topic == doc.topic)
            return {{"topic", doc.topic}, {"source", doc.source}, {"content", doc.content}};
    return {{"error", "Unknown documentation topic: " + topic},
            {"documentation", documentation_index()},
            {"hint", "Omit documentation or use an empty string to inspect setup; otherwise use one of the listed topic names."}};
}
} // namespace nebula::runtime

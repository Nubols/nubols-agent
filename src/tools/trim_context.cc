#include "tools/registry.hpp"

#include <cstdlib>
#include <string>

// Experimental (freehand.md, context_trim): the agent drops finished steps'
// outputs from what it is sent. The runner applies it; the chat keeps all.
void register_trim_context_tool() {
    register_tool(
        {"trim_context",
         "Remove the outputs of earlier steps from your context; the user's chat keeps them. Each step's results end "
         "with a meter line `step N`. The outputs of the given steps are replaced by your note, so write down in it "
         "what you still need from them. Trimming changes your context from the first trimmed step on, so that part "
         "is sent once more without the prompt cache: trimming large outputs of finished work pays off, trimming "
         "small or recent-but-needed ones does not.",
         {{"type", "object"},
          {"properties",
           {{"steps", {{"type", "string"}, {"description", "A step or a range, such as \"4\" or \"3-7\"."}}},
            {"note", {{"type", "string"}, {"description", "What you keep from those outputs (facts, numbers, paths)."}}}}},
          {"required", {"steps", "note"}}},
         [](const json& args, const ToolContext&) -> json {
             const std::string steps = args.value("steps", "");
             char* end = nullptr;
             const long first = std::strtol(steps.c_str(), &end, 10);
             long last = first;
             if (end && *end == '-')
                 last = std::strtol(end + 1, &end, 10);
             if (steps.empty() || !end || *end != '\0' || first < 1 || last < first)
                 return {{"error", "steps must be a step number or a range such as 3-7"}};
             return {{"ok", true}, {"first_step", first}, {"last_step", last}, {"note", args.value("note", "")}};
         }});
}

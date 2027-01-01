#pragma once
#include <algorithm>
#include <string>

// OpenAI's model list says GPT-6.3-Astra where OpenAI writes GPT-6.3 Astra.
// Other names are returned as they are.
inline std::string clean_model_name(std::string name) {
    if (name.rfind("GPT-", 0) == 0)
        std::replace(name.begin() + 4, name.end(), '-', ' ');
    return name;
}

#pragma once

#include <string>
#include <string_view>

#include "namespace/prefix.h"

namespace EloqKV
{

constexpr std::string_view kDefaultNamespace = "default";

inline std::string ComposeNamespaceKey(std::string_view ns,
                                       std::string_view key)
{
    if (ns.empty() || ns == kDefaultNamespace)
    {
        return std::string(key);
    }
    std::string ns_key;
    ns_key.reserve(ns.size() + key.size());
    ns_key.append(ns);
    ns_key.append(key);
    return ns_key;
}

inline std::string ComposeNamespaceKeyNext(std::string_view ns)
{
    if (ns.empty() || ns == kDefaultNamespace)
    {
        return "";
    }
    return NamespacePrefix::MakePrefixNext(ns);
}

}  // namespace EloqKV

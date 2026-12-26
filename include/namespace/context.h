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

/**
 * @brief Builds the pattern for the engine's keys in a namespace.
 *
 * The prefix can contain any byte, so those that mean something in a pattern
 * are escaped.
 * @param ns The namespace's prefix, empty for the default namespace.
 * @param pattern The pattern for the user's keys.
 * @return The pattern, empty if @p pattern is: every key matches.
 */
inline std::string ComposeNamespacePattern(std::string_view ns,
                                           std::string_view pattern)
{
    if (ns.empty() || ns == kDefaultNamespace || pattern.empty())
    {
        return std::string(pattern);
    }
    std::string ns_pattern;
    ns_pattern.reserve(2 * ns.size() + pattern.size());
    for (const char byte : ns)
    {
        if (std::string_view("*?[]\\").find(byte) != std::string_view::npos)
        {
            ns_pattern.push_back('\\');
        }
        ns_pattern.push_back(byte);
    }
    ns_pattern.append(pattern);
    return ns_pattern;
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

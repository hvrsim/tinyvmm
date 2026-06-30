#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tinyvmm {

class IniFile {
public:
    struct Entry {
        std::string key;
        std::string value;
        std::size_t line;
    };

    struct Section {
        std::string name;
        std::size_t line;
        std::vector<Entry> entries;
    };

    [[nodiscard]] static IniFile parseFile(std::string_view path);

    [[nodiscard]] std::span<const Section> sections() const { return m_sections; }

private:
    explicit IniFile(std::string path);

    void parseLine(std::string_view line, std::size_t lineNumber);
    [[nodiscard]] std::string errorPrefix(std::size_t lineNumber) const;

    std::string m_path;
    std::vector<Section> m_sections;
};

} // namespace tinyvmm

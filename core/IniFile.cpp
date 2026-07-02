#include "core/IniFile.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <stdexcept>
#include <utility>

namespace tinyvmm {

namespace {

    [[nodiscard]] bool isSpace(char value)
    {
        return std::isspace(static_cast<unsigned char>(value)) != 0;
    }

    [[nodiscard]] std::string_view trim(std::string_view value)
    {
        while (!value.empty() && isSpace(value.front()))
            value.remove_prefix(1);
        while (!value.empty() && isSpace(value.back()))
            value.remove_suffix(1);
        return value;
    }

    [[nodiscard]] std::string toLower(std::string_view value)
    {
        std::string out(value);
        std::ranges::transform(out, out.begin(), [](unsigned char byte) {
            return static_cast<char>(std::tolower(byte));
        });
        return out;
    }

    [[nodiscard]] bool isQuotedValueEscape(char value)
    {
        switch (value) {
        case 'n':
        case 'r':
        case 't':
        case '\\':
        case '"':
        case '\'':
            return true;
        default:
            return false;
        }
    }

    [[nodiscard]] bool quoteEndsLine(std::string_view line, std::size_t quoteIndex)
    {
        std::string_view rest = trim(line.substr(quoteIndex + 1));
        return rest.empty() || rest.front() == '#' || rest.front() == ';';
    }

    [[nodiscard]] std::string_view stripComment(std::string_view line)
    {
        char quote = 0;
        for (std::size_t i = 0; i < line.size(); ++i) {
            const char byte = line[i];
            if (quote != 0) {
                if (byte == '\\' && i + 1 < line.size() && isQuotedValueEscape(line[i + 1])
                    && (line[i + 1] != quote || !quoteEndsLine(line, i + 1))) {
                    ++i;
                    continue;
                }
                if (byte == quote)
                    quote = 0;
                continue;
            }

            if (byte == '"' || byte == '\'') {
                quote = byte;
                continue;
            }
            if (byte == '#' || byte == ';')
                return line.substr(0, i);
        }
        return line;
    }

    [[nodiscard]] std::string parseQuotedValue(std::string_view value, std::string_view prefix)
    {
        const char quote = value.front();
        std::string out;
        for (std::size_t i = 1; i < value.size(); ++i) {
            const char byte = value[i];
            if (byte == '\\' && i + 1 < value.size()) {
                if (value[i + 1] == quote && trim(value.substr(i + 2)).empty()) {
                    out.push_back(byte);
                    continue;
                }
                switch (value[i + 1]) {
                case 'n':
                    out.push_back('\n');
                    ++i;
                    break;
                case 'r':
                    out.push_back('\r');
                    ++i;
                    break;
                case 't':
                    out.push_back('\t');
                    ++i;
                    break;
                case '\\':
                case '"':
                case '\'':
                    out.push_back(value[i + 1]);
                    ++i;
                    break;
                default:
                    out.push_back(byte);
                    break;
                }
                continue;
            }

            if (byte == quote) {
                if (!trim(value.substr(i + 1)).empty())
                    throw std::runtime_error(std::string(prefix) + "unexpected text after quoted value");
                return out;
            }
            out.push_back(byte);
        }

        throw std::runtime_error(std::string(prefix) + "unterminated quoted value");
    }

    [[nodiscard]] std::string parseValue(std::string_view value, std::string_view prefix)
    {
        value = trim(value);
        if (value.empty())
            return {};
        if (value.front() == '"' || value.front() == '\'')
            return parseQuotedValue(value, prefix);
        return std::string(trim(value));
    }

} // namespace

IniFile::IniFile(std::string path)
    : m_path(std::move(path))
{
}

IniFile IniFile::parseFile(std::string_view path)
{
    std::ifstream file { std::string(path) };
    if (!file)
        throw std::runtime_error("cannot open config file: " + std::string(path));

    IniFile ini { std::string(path) };
    std::string line;
    for (std::size_t lineNumber = 1; std::getline(file, line); ++lineNumber)
        ini.parseLine(line, lineNumber);
    return ini;
}

void IniFile::parseLine(std::string_view line, std::size_t lineNumber)
{
    line = trim(stripComment(line));
    if (line.empty())
        return;

    if (line.front() == '[') {
        if (line.back() != ']')
            throw std::runtime_error(errorPrefix(lineNumber) + "malformed section header");

        std::string_view name = trim(line.substr(1, line.size() - 2));
        if (name.empty())
            throw std::runtime_error(errorPrefix(lineNumber) + "empty section name");

        m_sections.push_back({ toLower(name), lineNumber, {} });
        return;
    }

    if (m_sections.empty())
        throw std::runtime_error(errorPrefix(lineNumber) + "key/value pair appears before any section");

    const std::size_t separator = line.find('=');
    if (separator == std::string_view::npos)
        throw std::runtime_error(errorPrefix(lineNumber) + "expected key = value");

    std::string_view key = trim(line.substr(0, separator));
    if (key.empty())
        throw std::runtime_error(errorPrefix(lineNumber) + "empty key");

    m_sections.back().entries.push_back({ toLower(key), parseValue(line.substr(separator + 1), errorPrefix(lineNumber)), lineNumber });
}

std::string IniFile::errorPrefix(std::size_t lineNumber) const
{
    return m_path + ":" + std::to_string(lineNumber) + ": ";
}

} // namespace tinyvmm

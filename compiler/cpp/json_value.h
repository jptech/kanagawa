// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

#pragma once

#include <variant>
#include <map>
#include <vector>
#include <string>
#include <sstream>
#include <iomanip>

class JsonValue;

using JsonObject = std::map<std::string, JsonValue>;
using JsonArray = std::vector<JsonValue>;

class JsonValue
{
  public:
    enum class Type { Null, Bool, Number, String, Object, Array };

    // Constructors for all JSON types
    JsonValue() : _value(nullptr) {}
    JsonValue(bool value) : _value(value) {}
    JsonValue(int value) : _value(static_cast<double>(value)) {}
    JsonValue(size_t value) : _value(static_cast<double>(value)) {}
    JsonValue(double value) : _value(value) {}
    JsonValue(const std::string& value) : _value(value) {}
    JsonValue(const char* value) : _value(std::string(value)) {}
    JsonValue(const JsonObject& value) : _value(value) {}
    JsonValue(const JsonArray& value) : _value(value) {}

    JsonValue(const JsonValue&) = default;
    JsonValue& operator=(const JsonValue&) = default;

    // kgrust: noexcept, which MSVC's std::map and so the variant's own are not: a growing array copied all its elements
    JsonValue(JsonValue&& other) noexcept : _value(std::move(other._value)) {}

    JsonValue& operator=(JsonValue&& other) noexcept
    {
        _value = std::move(other._value);
        return *this;
    }

    // Factory methods
    static JsonValue CreateObject() { return JsonValue(JsonObject{}); }
    static JsonValue CreateArray() { return JsonValue(JsonArray{}); }

    // Type checking
    bool IsNull() const { return std::holds_alternative<std::nullptr_t>(_value); }
    bool IsBool() const { return std::holds_alternative<bool>(_value); }
    bool IsNumber() const { return std::holds_alternative<double>(_value); }
    bool IsString() const { return std::holds_alternative<std::string>(_value); }
    bool IsObject() const { return std::holds_alternative<JsonObject>(_value); }
    bool IsArray() const { return std::holds_alternative<JsonArray>(_value); }

    // Value access
    bool AsBool() const
    {
        assert(IsBool());
        return std::get<bool>(_value);
    }

    double AsNumber() const
    {
        assert(IsNumber());
        return std::get<double>(_value);
    }

    const std::string& AsString() const
    {
        assert(IsString());
        return std::get<std::string>(_value);
    }

    JsonObject& AsObject()
    {
        assert(IsObject());
        return std::get<JsonObject>(_value);
    }

    const JsonObject& AsObject() const
    {
        assert(IsObject());
        return std::get<JsonObject>(_value);
    }

    JsonArray& AsArray()
    {
        assert(IsArray());
        return std::get<JsonArray>(_value);
    }

    const JsonArray& AsArray() const
    {
        assert(IsArray());
        return std::get<JsonArray>(_value);
    }

    // Operations
    void AddMember(const std::string& key, const JsonValue& value)
    {
        assert(IsObject());
        AsObject()[key] = value;
    }

    // kgrust: the same, without copying a value the caller is done with
    void AddMember(const std::string& key, JsonValue&& value)
    {
        assert(IsObject());
        AsObject()[key] = std::move(value);
    }

    void PushBack(const JsonValue& value)
    {
        assert(IsArray());
        AsArray().push_back(value);
    }

    void PushBack(JsonValue&& value)
    {
        assert(IsArray());
        AsArray().push_back(std::move(value));
    }

    // Compatibility method for RapidJSON replacement
    JsonValue Move() { return std::move(*this); }

    // Serialization with 4-space indentation
    std::string ToString(bool pretty = true, int indent = 0) const
    {
        std::string result;
        AppendTo(result, pretty, indent);
        return result;
    }

    // kgrust: WriteToStream's bytes, appended to a string. WriteToStream
    // formatted through an ostream, and escaped every string through an
    // ostringstream of its own; this appends directly (the rare non-integer
    // number still goes through upstream's ostream formatting).
    void AppendTo(std::string& out, bool pretty = true, int indent = 0) const
    {
        switch (GetType())
        {
        case Type::Null:
            out += "null";
            break;
        case Type::Bool:
            out += (AsBool() ? "true" : "false");
            break;
        case Type::Number:
            {
                double num = AsNumber();
                if (num == static_cast<long long>(num))
                {
                    out += std::to_string(static_cast<long long>(num));
                }
                else
                {
                    std::ostringstream ss;
                    WriteToStream(ss, pretty, indent);
                    out += ss.str();
                }
            }
            break;
        case Type::String:
            out += '"';
            AppendEscaped(out, AsString());
            out += '"';
            break;
        case Type::Object:
            {
                const JsonObject& obj = AsObject();
                out += '{';
                if (pretty && !obj.empty())
                {
                    out += '\n';
                    bool first = true;
                    for (const auto& pair : obj)
                    {
                        if (!first)
                        {
                            out += ",\n";
                        }
                        first = false;
                        AppendIndent(out, indent + 1);
                        out += '"';
                        AppendEscaped(out, pair.first);
                        out += "\": ";
                        pair.second.AppendTo(out, pretty, indent + 1);
                    }
                    out += '\n';
                    AppendIndent(out, indent);
                }
                out += '}';
            }
            break;
        case Type::Array:
            {
                const JsonArray& arr = AsArray();
                out += '[';
                if (pretty && !arr.empty())
                {
                    out += '\n';
                    for (size_t i = 0; i < arr.size(); ++i)
                    {
                        if (i > 0)
                        {
                            out += ",\n";
                        }
                        AppendIndent(out, indent + 1);
                        arr[i].AppendTo(out, pretty, indent + 1);
                    }
                    out += '\n';
                    AppendIndent(out, indent);
                }
                else if (!arr.empty())
                {
                    for (size_t i = 0; i < arr.size(); ++i)
                    {
                        if (i > 0)
                        {
                            out += ",";
                        }
                        arr[i].AppendTo(out, pretty, indent + 1);
                    }
                }
                out += ']';
            }
            break;
        }
    }

    void WriteToStream(std::ostream& os, bool pretty = true, int indent = 0) const
    {
        switch (GetType())
        {
        case Type::Null:
            os << "null";
            break;
        case Type::Bool:
            os << (AsBool() ? "true" : "false");
            break;
        case Type::Number:
            {
                double num = AsNumber();
                // Check if it's an integer value
                if (num == static_cast<long long>(num))
                {
                    os << static_cast<long long>(num);
                }
                else
                {
                    // Use a temporary stringstream to format the number
                    std::ostringstream tempSS;
                    tempSS << std::fixed << std::setprecision(15) << num;
                    std::string numStr = tempSS.str();

                    // Remove trailing zeros
                    size_t decimalPos = numStr.find('.');
                    if (decimalPos != std::string::npos)
                    {
                        numStr.erase(numStr.find_last_not_of('0') + 1, std::string::npos);
                        if (numStr.back() == '.')
                            numStr.pop_back();
                    }
                    os << numStr;
                }
            }
            break;
        case Type::String:
            os << '"' << EscapeString(AsString()) << '"';
            break;
        case Type::Object:
            {
                const JsonObject& obj = AsObject();
                os << '{';
                if (pretty && !obj.empty())
                {
                    os << '\n';
                    bool first = true;
                    for (const auto& pair : obj)
                    {
                        if (!first)
                        {
                            os << ",\n";
                        }
                        first = false;
                        WriteIndent(os, indent + 1);
                        os << '"' << EscapeString(pair.first) << "\": ";
                        pair.second.WriteToStream(os, pretty, indent + 1);
                    }
                    os << '\n';
                    WriteIndent(os, indent);
                }
                os << '}';
            }
            break;
        case Type::Array:
            {
                const JsonArray& arr = AsArray();
                os << '[';
                if (pretty && !arr.empty())
                {
                    os << '\n';
                    for (size_t i = 0; i < arr.size(); ++i)
                    {
                        if (i > 0)
                        {
                            os << ",\n";
                        }
                        WriteIndent(os, indent + 1);
                        arr[i].WriteToStream(os, pretty, indent + 1);
                    }
                    os << '\n';
                    WriteIndent(os, indent);
                }
                else if (!arr.empty())
                {
                    for (size_t i = 0; i < arr.size(); ++i)
                    {
                        if (i > 0)
                        {
                            os << ",";
                        }
                        arr[i].WriteToStream(os, pretty, indent + 1);
                    }
                }
                os << ']';
            }
            break;
        }
    }

    Type GetType() const
    {
        if (std::holds_alternative<std::nullptr_t>(_value)) return Type::Null;
        if (std::holds_alternative<bool>(_value)) return Type::Bool;
        if (std::holds_alternative<double>(_value)) return Type::Number;
        if (std::holds_alternative<std::string>(_value)) return Type::String;
        if (std::holds_alternative<JsonObject>(_value)) return Type::Object;
        if (std::holds_alternative<JsonArray>(_value)) return Type::Array;
        return Type::Null;
    }

  private:
    std::variant<std::nullptr_t, bool, double, std::string, JsonObject, JsonArray> _value;

    static void AppendIndent(std::string& out, int indent)
    {
        if (indent > 0)
        {
            out.append(static_cast<size_t>(indent) * 4, ' ');
        }
    }

    // EscapeString's bytes, appended
    static void AppendEscaped(std::string& out, const std::string& str)
    {
        static const char hexDigits[] = "0123456789abcdef";

        size_t clean = 0; // start of the run of characters copied as they are

        for (size_t i = 0; i < str.size(); ++i)
        {
            const char c = str[i];
            const char* escape = nullptr;

            switch (c)
            {
            case '\"':
                escape = "\\\"";
                break;
            case '\\':
                escape = "\\\\";
                break;
            case '/':
                escape = "\\/";
                break;
            case '\b':
                escape = "\\b";
                break;
            case '\f':
                escape = "\\f";
                break;
            case '\n':
                escape = "\\n";
                break;
            case '\r':
                escape = "\\r";
                break;
            case '\t':
                escape = "\\t";
                break;
            default:
                if (static_cast<unsigned char>(c) >= 0x20)
                {
                    continue;
                }
                break;
            }

            out.append(str, clean, i - clean);
            clean = i + 1;

            if (escape)
            {
                out += escape;
            }
            else
            {
                // as `ss << "\\u" << std::hex << std::setw(4) << std::setfill('0') << int(c)`, c < 0x20
                const int value = static_cast<int>(c);
                out += "\\u00";
                out += hexDigits[(value >> 4) & 0xf];
                out += hexDigits[value & 0xf];
            }
        }

        out.append(str, clean, std::string::npos);
    }

    void WriteIndent(std::ostream& os, int indent) const
    {
        for (int i = 0; i < indent * 4; ++i)
        {
            os << ' ';
        }
    }

    std::string EscapeString(const std::string& str) const
    {
        std::ostringstream ss;
        for (char c : str)
        {
            switch (c)
            {
            case '\"':
                ss << "\\\"";
                break;
            case '\\':
                ss << "\\\\";
                break;
            case '/':
                ss << "\\/";
                break;
            case '\b':
                ss << "\\b";
                break;
            case '\f':
                ss << "\\f";
                break;
            case '\n':
                ss << "\\n";
                break;
            case '\r':
                ss << "\\r";
                break;
            case '\t':
                ss << "\\t";
                break;
            default:
                if (static_cast<unsigned char>(c) < 0x20)
                {
                    ss << "\\u" << std::hex << std::setw(4) << std::setfill('0') << static_cast<int>(c);
                }
                else
                {
                    ss << c;
                }
                break;
            }
        }
        return ss.str();
    }
};

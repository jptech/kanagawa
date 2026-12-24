// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

#pragma once

#include "json_value.h"
#include "output_timing.h"
#include "text_file_stream.h"

class JsonWriter
{
  public:
    JsonWriter(const std::string& fileName)
    {
        _outputFile.Open(fileName.c_str());
        _document = JsonValue::CreateObject();
    }

    ~JsonWriter()
    {
        OutputStageTimer timer("Output: JSON serialise and write");

        std::string jsonString = _document.ToString(true);
        _outputFile.Str().write(jsonString.c_str(), jsonString.length());
    }

    JsonValue SerializeString(const std::string& s)
    {
        return JsonValue(s);
    }

    JsonValue SerializeSizeT(const size_t s)
    {
        return JsonValue(s);
    }

    JsonValue SerializeMpInt(const mp_int& m)
    {
        std::ostringstream str;
        str << m;
        return SerializeString(str.str());
    }

    JsonValue SerializeBool(const bool b)
    {
        return JsonValue(b);
    }

    // Dummy allocator for API compatibility
    struct DummyAllocator {};
    DummyAllocator& Allocator()
    {
        static DummyAllocator dummy;
        return dummy;
    }

    template <typename NameT, typename ValueT> void AddMember(const NameT& name, ValueT& value)
    {
        _document.AddMember(name, value);
    }

    // kgrust: the same, without copying a value the caller is done with
    template <typename NameT> void AddMember(const NameT& name, JsonValue&& value)
    {
        _document.AddMember(name, std::move(value));
    }

  protected:
    JsonValue _document;

  private:
    TextFileStream _outputFile;
};

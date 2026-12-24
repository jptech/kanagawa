// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

#pragma once

#include <future>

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

    // Assigns the document to a string instead
    JsonWriter(std::string* const destination) : _destination(destination) { _document = JsonValue::CreateObject(); }

    ~JsonWriter()
    {
        OutputStageTimer timer("Output: JSON serialise and write");

        std::string jsonString = _serialized.valid() ? _serialized.get() : _document.ToString(true);

        if (_destination)
        {
            *_destination = std::move(jsonString);
        }
        else
        {
            _outputFile.Str().write(jsonString.c_str(), jsonString.length());
        }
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

    // Serialises the document in another thread. It is complete: nothing can be added after this
    void StartSerializing()
    {
        _serialized = std::async(std::launch::async,
                                 [this]()
                                 {
                                     const JsonValue document = std::move(_document);

                                     return document.ToString(true);
                                 });
    }

  protected:
    JsonValue _document;

  private:
    TextFileStream _outputFile;
    std::string* const _destination = nullptr;
    std::future<std::string> _serialized;
};

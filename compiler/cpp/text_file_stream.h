// An output file in the C library's text mode.
//
// On Windows std::ofstream leaves the line breaks to the C runtime, which
// hands the file to the system in pieces of 5 KB, however large the text is:
// 2-3% of the backend's time for a .sv and its reports of 20 MB. There the
// file is a binary one, and the line breaks are replaced here.
#pragma once

#include <algorithm>
#include <cstring>
#include <fstream>
#include <ostream>
#include <streambuf>
#include <string>

#ifdef _WIN32
// Passes on what is written to it with a carriage return before every line feed, as the C runtime does
class CarriageReturnInserter : public std::streambuf
{
  public:
    explicit CarriageReturnInserter(std::streambuf& file) : _file(file) {}

  protected:
    int_type overflow(const int_type c) override
    {
        if (traits_type::eq_int_type(c, traits_type::eof()))
        {
            return traits_type::not_eof(c);
        }

        const char character = traits_type::to_char_type(c);

        return (1 == xsputn(&character, 1)) ? c : traits_type::eof();
    }

    std::streamsize xsputn(const char* const text, const std::streamsize size) override
    {
        const char* const end = text + size;

        for (const char* position = text; position != end;)
        {
            const char* const pieceEnd = position + std::min<std::streamsize>(end - position, c_pieceSize);

            _piece.clear();

            while (position != pieceEnd)
            {
                const void* const found = std::memchr(position, '\n', pieceEnd - position);
                const char* const lineEnd = found ? static_cast<const char*>(found) : pieceEnd;

                _piece.append(position, lineEnd);
                position = lineEnd;

                if (found)
                {
                    _piece.append("\r\n");
                    position++;
                }
            }

            const std::streamsize pieceSize = static_cast<std::streamsize>(_piece.size());

            if (_file.sputn(_piece.data(), pieceSize) != pieceSize)
            {
                return 0;
            }
        }

        return size;
    }

    int sync() override { return _file.pubsync(); }

  private:
    static constexpr std::streamsize c_pieceSize = 256 * 1024;

    std::streambuf& _file;
    std::string _piece;
};
#endif

class TextFileStream
{
  public:
    // Throws if the file cannot be opened. Str() throws when writing fails, as streams from OpenOutputFileStream do
    void Open(const char* const fileName)
    {
#ifdef _WIN32
        OpenOutputFileStream(_file, fileName, true);
        _text.exceptions(_file.exceptions());
#else
        OpenOutputFileStream(_file, fileName);
#endif
    }

    bool IsOpen() const { return _file.is_open(); }

    void Close() { _file.close(); }

#ifdef _WIN32
    std::ostream& Str() { return _text; }

  private:
    std::ofstream _file;
    CarriageReturnInserter _inserter{*_file.rdbuf()};
    std::ostream _text{&_inserter};
#else
    std::ostream& Str() { return _file; }

  private:
    std::ofstream _file;
#endif
};

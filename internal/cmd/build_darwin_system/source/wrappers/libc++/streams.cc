// The standard streams. Those of the host library write to the host's own descriptors; these use the stdio files of
// the process.
#include <cstdio>
#include <cwchar>
#include <istream>
#include <new>
#include <ostream>

#include "swipterm.h"

namespace {

enum class standard { input, output, error };

FILE *standard_file(standard which) {
    switch (which) {
    case standard::input:
        return stdin;
    case standard::output:
        return stdout;
    case standard::error:
        return stderr;
    }
}

// Unbuffered, like libc++'s own standard stream buffers: the stdio file does the buffering.
class narrow_buffer final : public std::streambuf {
public:
    explicit narrow_buffer(standard which) : which(which) {}

protected:
    int_type overflow(int_type character) override {
        if (traits_type::eq_int_type(character, traits_type::eof())) {
            return traits_type::not_eof(character);
        }
        return std::fputc(traits_type::to_char_type(character), standard_file(which)) == EOF ? traits_type::eof()
                                                                                             : character;
    }

    std::streamsize xsputn(const char *data, std::streamsize count) override {
        return (std::streamsize)std::fwrite(data, 1, (size_t)count, standard_file(which));
    }

    int sync() override { return which == standard::input || std::fflush(standard_file(which)) == 0 ? 0 : -1; }

    int_type underflow() override {
        FILE *file = standard_file(which);
        int character = std::fgetc(file);
        if (character == EOF) {
            return traits_type::eof();
        }
        std::ungetc(character, file);
        return character;
    }

    int_type uflow() override {
        int character = std::fgetc(standard_file(which));
        if (character == EOF) {
            return traits_type::eof();
        }
        last = character;
        return character;
    }

    std::streamsize xsgetn(char *data, std::streamsize count) override {
        std::streamsize done = (std::streamsize)std::fread(data, 1, (size_t)count, standard_file(which));
        if (done > 0) {
            last = (unsigned char)data[done - 1];
        }
        return done;
    }

    int_type pbackfail(int_type character) override {
        int byte = traits_type::eq_int_type(character, traits_type::eof()) ? last : character;
        if (byte == EOF || std::ungetc(byte, standard_file(which)) == EOF) {
            return traits_type::eof();
        }
        last = EOF;
        return traits_type::not_eof(character);
    }

private:
    standard which;
    int last = EOF;
};

class wide_buffer final : public std::wstreambuf {
public:
    explicit wide_buffer(standard which) : which(which) {}

protected:
    int_type overflow(int_type character) override {
        if (traits_type::eq_int_type(character, traits_type::eof())) {
            return traits_type::not_eof(character);
        }
        return std::fputwc(traits_type::to_char_type(character), standard_file(which)) == WEOF ? traits_type::eof()
                                                                                               : character;
    }

    int sync() override { return which == standard::input || std::fflush(standard_file(which)) == 0 ? 0 : -1; }

    int_type underflow() override {
        FILE *file = standard_file(which);
        wint_t wide = std::fgetwc(file);
        if (wide == WEOF) {
            return traits_type::eof();
        }
        std::ungetwc(wide, file);
        return (int_type)wide;
    }

    int_type uflow() override {
        wint_t wide = std::fgetwc(standard_file(which));
        if (wide == WEOF) {
            return traits_type::eof();
        }
        last = wide;
        return (int_type)wide;
    }

    int_type pbackfail(int_type character) override {
        wint_t wide = traits_type::eq_int_type(character, traits_type::eof()) ? last : (wint_t)character;
        if (wide == WEOF || std::ungetwc(wide, standard_file(which)) == WEOF) {
            return traits_type::eof();
        }
        last = WEOF;
        return traits_type::not_eof(character);
    }

private:
    standard which;
    wint_t last = WEOF;
};

narrow_buffer in_buffer{standard::input};
narrow_buffer out_buffer{standard::output};
narrow_buffer err_buffer{standard::error};
wide_buffer win_buffer{standard::input};
wide_buffer wout_buffer{standard::output};
wide_buffer werr_buffer{standard::error};

} // namespace

// The stream objects, which <iostream> declares and this library defines. Like libc++'s, they are never destroyed, so
// that destructors of static objects can still use them.
#define STREAM(type, name, symbol)                                                                                     \
    extern "C" SWIPTERM_EXPORT alignas(type) char name##_storage[sizeof(type)] __asm__(symbol);                       \
    alignas(type) char name##_storage[sizeof(type)];
STREAM(std::istream, cin, "__ZNSt3__13cinE")
STREAM(std::ostream, cout, "__ZNSt3__14coutE")
STREAM(std::ostream, cerr, "__ZNSt3__14cerrE")
STREAM(std::ostream, clog, "__ZNSt3__14clogE")
STREAM(std::wistream, wcin, "__ZNSt3__14wcinE")
STREAM(std::wostream, wcout, "__ZNSt3__15wcoutE")
STREAM(std::wostream, wcerr, "__ZNSt3__15wcerrE")
STREAM(std::wostream, wclog, "__ZNSt3__15wclogE")
#undef STREAM

namespace {

// Created after the buffers, and before the static initializers of the images that use the streams run.
struct streams {
    streams() {
        auto cin = new (cin_storage) std::istream(&in_buffer);
        auto cout = new (cout_storage) std::ostream(&out_buffer);
        auto cerr = new (cerr_storage) std::ostream(&err_buffer);
        new (clog_storage) std::ostream(&err_buffer);
        auto wcin = new (wcin_storage) std::wistream(&win_buffer);
        auto wcout = new (wcout_storage) std::wostream(&wout_buffer);
        auto wcerr = new (wcerr_storage) std::wostream(&werr_buffer);
        new (wclog_storage) std::wostream(&werr_buffer);
        cin->tie(cout);
        cerr->tie(cout);
        cerr->setf(std::ios_base::unitbuf);
        wcin->tie(wcout);
        wcerr->tie(wcout);
        wcerr->setf(std::ios_base::unitbuf);
    }
} created;

} // namespace

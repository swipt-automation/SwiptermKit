// The standard streams of guest C++ programs. Host libc++ would write std::cout and its siblings to the host's own
// descriptors; these forward to the stdio files of the guest process that uses them instead.

// Its C++ form must not be declared inside extern "C".
#include <stdatomic.h>
#include <wchar.h>

extern "C" {
#include "darwin_internal.h"
#include "darwin_libc.h"

int shim_fgetc(FILE *file);
int shim_ungetc(int character, FILE *file);
size_t shim_fread(void *buffer, size_t size, size_t count, FILE *file);
wint_t shim_fgetwc(FILE *file);
wint_t shim_fputwc(wchar_t wide, FILE *file);
wint_t shim_ungetwc(wint_t wide, FILE *file);
}

#include <istream>
#include <new>
#include <ostream>

namespace {

enum class standard { input, output, error };

FILE *standard_file(standard which) {
    darwin_libc *libc = darwin_libc_current();
    switch (which) {
    case standard::input:
        return libc->stdin_file;
    case standard::output:
        return libc->stdout_file;
    case standard::error:
        return libc->stderr_file;
    }
}

// Unbuffered, like libc++'s own standard stream buffers: the guest FILE does the buffering.
class narrow_buffer final : public std::streambuf {
public:
    explicit narrow_buffer(standard which) : which(which) {}

protected:
    int_type overflow(int_type character) override {
        if (traits_type::eq_int_type(character, traits_type::eof())) {
            return traits_type::not_eof(character);
        }
        char byte = traits_type::to_char_type(character);
        return shim_fwrite(&byte, 1, 1, standard_file(which)) == 1 ? character : traits_type::eof();
    }

    std::streamsize xsputn(const char *data, std::streamsize count) override {
        return (std::streamsize)shim_fwrite(data, 1, (size_t)count, standard_file(which));
    }

    int sync() override { return which == standard::input || shim_fflush(standard_file(which)) == 0 ? 0 : -1; }

    int_type underflow() override {
        FILE *file = standard_file(which);
        int character = shim_fgetc(file);
        if (character == EOF) {
            return traits_type::eof();
        }
        shim_ungetc(character, file);
        return character;
    }

    int_type uflow() override {
        int character = shim_fgetc(standard_file(which));
        if (character == EOF) {
            return traits_type::eof();
        }
        last = character;
        return character;
    }

    std::streamsize xsgetn(char *data, std::streamsize count) override {
        std::streamsize done = (std::streamsize)shim_fread(data, 1, (size_t)count, standard_file(which));
        if (done > 0) {
            last = (unsigned char)data[done - 1];
        }
        return done;
    }

    int_type pbackfail(int_type character) override {
        int byte = traits_type::eq_int_type(character, traits_type::eof()) ? last : character;
        if (byte == EOF || shim_ungetc(byte, standard_file(which)) == EOF) {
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
        return shim_fputwc(traits_type::to_char_type(character), standard_file(which)) == WEOF ? traits_type::eof()
                                                                                               : character;
    }

    int sync() override { return which == standard::input || shim_fflush(standard_file(which)) == 0 ? 0 : -1; }

    int_type underflow() override {
        FILE *file = standard_file(which);
        wint_t wide = shim_fgetwc(file);
        if (wide == WEOF) {
            return traits_type::eof();
        }
        shim_ungetwc(wide, file);
        return (int_type)wide;
    }

    int_type uflow() override {
        wint_t wide = shim_fgetwc(standard_file(which));
        if (wide == WEOF) {
            return traits_type::eof();
        }
        last = wide;
        return (int_type)wide;
    }

    int_type pbackfail(int_type character) override {
        wint_t wide = traits_type::eq_int_type(character, traits_type::eof()) ? last : (wint_t)character;
        if (wide == WEOF || shim_ungetwc(wide, standard_file(which)) == WEOF) {
            return traits_type::eof();
        }
        last = WEOF;
        return traits_type::not_eof(character);
    }

private:
    standard which;
    wint_t last = WEOF;
};

struct streams {
    streams() {
        cin.tie(&cout);
        cerr.tie(&cout);
        cerr.setf(std::ios_base::unitbuf);
        wcin.tie(&wcout);
        wcerr.tie(&wcout);
        wcerr.setf(std::ios_base::unitbuf);
    }

    narrow_buffer in_buffer{standard::input};
    narrow_buffer out_buffer{standard::output};
    narrow_buffer err_buffer{standard::error};
    wide_buffer win_buffer{standard::input};
    wide_buffer wout_buffer{standard::output};
    wide_buffer werr_buffer{standard::error};
    std::istream cin{&in_buffer};
    std::ostream cout{&out_buffer};
    std::ostream cerr{&err_buffer};
    std::ostream clog{&err_buffer};
    std::wistream wcin{&win_buffer};
    std::wostream wcout{&wout_buffer};
    std::wostream wcerr{&werr_buffer};
    std::wostream wclog{&werr_buffer};
};

// The streams of resident images, which every process shares. Guest threads may still use them while the host exits.
union shared_streams {
    shared_streams() : value() {}
    ~shared_streams() {}
    streams value;
} shared;

// Each process gets streams of its own, in its heap, which goes away with it, so they are never destroyed.
streams *process_streams(darwin_domain *domain) {
    if (domain == nullptr) {
        return &shared.value;
    }
    void **slot = &domain->libc->cxx_streams;
    void *current = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (current != nullptr) {
        return static_cast<streams *>(current);
    }
    void *memory = darwin_heap_alloc(domain, sizeof(streams), alignof(streams));
    if (memory == nullptr) {
        return &shared.value;
    }
    streams *created = new (memory) streams();
    if (!__atomic_compare_exchange_n(slot, &current, created, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        created->~streams();
        darwin_heap_free(domain, memory);
        return static_cast<streams *>(current);
    }
    return created;
}

#define STREAM(member)                                                                                                 \
    void *member##_object(darwin_domain *domain) {                                                                    \
        return &process_streams(domain)->member;                                                                       \
    }
STREAM(cin)
STREAM(cout)
STREAM(cerr)
STREAM(clog)
STREAM(wcin)
STREAM(wcout)
STREAM(wcerr)
STREAM(wclog)
#undef STREAM

} // namespace

#define LIBCXX "/usr/lib/libc++.1.dylib"
DARWIN_OVERRIDE_PROCESS_OBJECT(LIBCXX, "__ZNSt3__13cinE", cin_object)
DARWIN_OVERRIDE_PROCESS_OBJECT(LIBCXX, "__ZNSt3__14coutE", cout_object)
DARWIN_OVERRIDE_PROCESS_OBJECT(LIBCXX, "__ZNSt3__14cerrE", cerr_object)
DARWIN_OVERRIDE_PROCESS_OBJECT(LIBCXX, "__ZNSt3__14clogE", clog_object)
DARWIN_OVERRIDE_PROCESS_OBJECT(LIBCXX, "__ZNSt3__14wcinE", wcin_object)
DARWIN_OVERRIDE_PROCESS_OBJECT(LIBCXX, "__ZNSt3__15wcoutE", wcout_object)
DARWIN_OVERRIDE_PROCESS_OBJECT(LIBCXX, "__ZNSt3__15wcerrE", wcerr_object)
DARWIN_OVERRIDE_PROCESS_OBJECT(LIBCXX, "__ZNSt3__15wclogE", wclog_object)

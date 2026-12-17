// file_hash.h against known answers (FIPS 180 examples) and, given files, against coreutils' sha1sum / sha256sum and
// git hash-object (pass: path expected-sha256 expected-git-blob ...).
#include "file_hash.h"

#include <cstdio>
#include <string>

static int fails = 0;
static void expect(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++fails;
}

int main(int argc, char** argv) {
    using namespace filehash;
    expect(sha256Of("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "SHA-256 of nothing");
    expect(sha256Of("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "SHA-256 of abc");
    expect(sha256Of("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
               "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1", "SHA-256 of the two-block example");
    expect(sha1Of("abc") == "a9993e364706816aba3e25717850c26c9cd0d89d", "SHA-1 of abc");
    expect(sha1Of("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") == "84983e441c3bd26ebaae4aa1f95129e5e54670f1", "SHA-1 of the two-block example");
    expect(sha256Of(std::string(1000000, 'a')) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "SHA-256 of a million a's");
    expect(sha1Of("blob 0" + std::string(1, '\0')) == "e69de29bb2d1d6434b8b29ae775ad8c2e48c5391", "git's id of an empty blob");
    for (int a = 1; a + 2 < argc; a += 3) {
        const std::string s = sha256(argv[a]), g = gitBlob(argv[a]);
        std::printf("  %s\n    sha256 %s\n    git    %s\n", argv[a], s.c_str(), g.c_str());
        expect(s == argv[a + 1], "file SHA-256 matches sha256sum");
        expect(g == argv[a + 2], "file git blob id matches git hash-object");
    }
    std::printf("%d failed\n", fails);
    return fails ? 1 : 0;
}

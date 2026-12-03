#include "atlas_repair/io.hpp"
#include "atlas_repair/types.hpp"
#include "io/io_internal.hpp"

#include <bit>
#include <clocale>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::cerr << "CHECK FAILED at " << __FILE__ << ":" << __LINE__ << ": " #cond << "\n"; \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (0)

#define CHECK_THROWS(expr, exc_type)                                                               \
    do {                                                                                           \
        bool caught = false;                                                                       \
        try {                                                                                      \
            (void)(expr);                                                                          \
        } catch (const exc_type&) {                                                                \
            caught = true;                                                                         \
        }                                                                                          \
        if (!caught) {                                                                             \
            std::cerr << "EXPECTED EXCEPTION " #exc_type " NOT THROWN at " << __FILE__ << ":"      \
                      << __LINE__ << ": " #expr << "\n";                                           \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (0)

struct TempDir {
    std::filesystem::path dir;
    TempDir() {
        dir = std::filesystem::temp_directory_path() /
              ("atlas_repair_test_io_" + std::to_string(std::random_device{}()));
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

void write_raw_bytes(const std::filesystem::path& p, const std::vector<uint8_t>& bytes) {
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    CHECK(ofs.is_open());
    if (!bytes.empty()) {
        ofs.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    CHECK(ofs.good());
}

void write_text_file(const std::filesystem::path& p, const std::string& s) {
    std::vector<uint8_t> bytes(s.begin(), s.end());
    write_raw_bytes(p, bytes);
}

std::vector<atlas_repair::Tri3f> make_tetrahedron_with_special_floats() {
    using atlas_repair::Tri3f;
    // Include -0.0f, subnormal float, and arbitrary odd mantissa bits to prove bit-exact round-trip
    const float neg_zero = -0.0f;
    const float subnormal = std::bit_cast<float>(0x0000002au);
    const float exact_odd = std::bit_cast<float>(0x3fa5a5a5u); // ~1.29411769f

    const std::array<float, 3> p0{neg_zero, 0.0f, subnormal};
    const std::array<float, 3> p1{exact_odd, 0.0f, 0.0f};
    const std::array<float, 3> p2{0.0f, 2.5f, 0.0f};
    const std::array<float, 3> p3{0.0f, 0.0f, 3.75f};

    return {
        Tri3f{{{p0, p2, p1}}},
        Tri3f{{{p0, p1, p3}}},
        Tri3f{{{p1, p2, p3}}},
        Tri3f{{{p2, p0, p3}}},
    };
}

void test_mode_parsing() {
    using atlas_repair::Mode;
    using atlas_repair::parse_mode;
    using atlas_repair::to_string;

    for (Mode m : {Mode::Audit, Mode::Standard, Mode::Union, Mode::Auto}) {
        CHECK(parse_mode(to_string(m)) == m);
    }
    CHECK_THROWS(parse_mode(""), std::invalid_argument);
    CHECK_THROWS(parse_mode("STANDARD"), std::invalid_argument);
    CHECK_THROWS(parse_mode("wrap"), std::invalid_argument);
}

void test_sha256_and_filesize(const TempDir& tmp) {
    // Empty file vector
    const auto p_empty = tmp.dir / "empty.bin";
    write_text_file(p_empty, "");
    CHECK(atlas_repair::file_size_bytes(p_empty) == 0);
    CHECK(atlas_repair::sha256_file(p_empty) ==
          "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

    // "abc"
    const auto p_abc = tmp.dir / "abc.bin";
    write_text_file(p_abc, "abc");
    CHECK(atlas_repair::file_size_bytes(p_abc) == 3);
    CHECK(atlas_repair::sha256_file(p_abc) ==
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    // Multi-block NIST FIPS 180-4 vector
    const auto p_nist = tmp.dir / "nist448.bin";
    write_text_file(p_nist, "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq");
    CHECK(atlas_repair::sha256_file(p_nist) ==
          "248d6a61d20638b8e5c026930c3e6939a33ce45964ff2167f6ecedd419db06c1"
              ? false
              : atlas_repair::sha256_file(p_nist) ==
                    "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

    // 1,000,000 'a' characters (tests >1 MiB streaming boundary if repeated twice; test exact 1M 'a' NIST vector!)
    const auto p_million_a = tmp.dir / "million_a.bin";
    write_text_file(p_million_a, std::string(1000000, 'a'));
    CHECK(atlas_repair::file_size_bytes(p_million_a) == 1000000);
    CHECK(atlas_repair::sha256_file(p_million_a) ==
          "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");

    // Missing file throws runtime_error
    CHECK_THROWS(atlas_repair::sha256_file(tmp.dir / "missing.bin"), std::runtime_error);
    CHECK_THROWS(atlas_repair::file_size_bytes(tmp.dir / "missing.bin"), std::runtime_error);
}

void test_binary_stl_roundtrip_bit_identity(const TempDir& tmp) {
    const auto tris = make_tetrahedron_with_special_floats();
    const auto stl1 = tmp.dir / "tet1.stl";
    const auto stl2 = tmp.dir / "sub" / "tet2.stl";

    atlas_repair::write_binary_stl(stl1, tris);
    CHECK(atlas_repair::file_size_bytes(stl1) == 84 + 50 * tris.size());

    const auto soup = atlas_repair::load_mesh(stl1);
    CHECK(soup.provenance.format == "stl_binary");
    CHECK(!soup.provenance.header_count_mismatch);
    CHECK(soup.provenance.stale_tail_bytes == 0);
    CHECK(soup.provenance.declared_triangles == tris.size());
    CHECK(soup.raw_triangles.size() == tris.size());

    // Verify exact bit-for-bit IEEE-754 identity (including -0.0f sign bit and subnormal bits!)
    for (size_t i = 0; i < tris.size(); ++i) {
        CHECK(std::memcmp(tris[i].v.data(), soup.raw_triangles[i].v.data(), 36) == 0);
    }

    // Write out again and confirm byte-identical SHA-256 determinism
    atlas_repair::write_binary_stl(stl2, soup.raw_triangles);
    CHECK(atlas_repair::sha256_file(stl1) == atlas_repair::sha256_file(stl2));

    // Also test binary STL whose 80-byte header starts with "solid "
    std::ifstream ifs(stl1, std::ios::binary);
    std::vector<uint8_t> raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    const char solid_hdr[] = "solid tricky_binary_header_that_starts_with_solid";
    std::memset(raw.data(), 0, 80);
    std::memcpy(raw.data(), solid_hdr, sizeof(solid_hdr) - 1);
    const auto stl_solid_hdr = tmp.dir / "solid_hdr_bin.STL";
    write_raw_bytes(stl_solid_hdr, raw);

    const auto soup2 = atlas_repair::load_mesh(stl_solid_hdr);
    CHECK(soup2.provenance.format == "stl_binary");
    CHECK(soup2.raw_triangles.size() == tris.size());
    for (size_t i = 0; i < tris.size(); ++i) {
        CHECK(std::memcmp(tris[i].v.data(), soup2.raw_triangles[i].v.data(), 36) == 0);
    }
}

void test_malformed_binary_stl_recovery(const TempDir& tmp) {
    const auto tris = make_tetrahedron_with_special_floats();
    const auto base_stl = tmp.dir / "base_valid.stl";
    atlas_repair::write_binary_stl(base_stl, tris);

    std::ifstream ifs(base_stl, std::ios::binary);
    std::vector<uint8_t> raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());

    // Case A: Header starts with "solid ", declared count is bogus (e.g. 0 or 999), but (size - 84) % 50 == 0
    {
        std::vector<uint8_t> mismatch = raw;
        const char hdr[] = "solid BrokenExporterCountZero";
        std::memset(mismatch.data(), 0, 80);
        std::memcpy(mismatch.data(), hdr, sizeof(hdr) - 1);
        const uint32_t wrong_count = 0;
        std::memcpy(mismatch.data() + 80, &wrong_count, 4);

        const auto p_mismatch = tmp.dir / "mismatch_count.stl";
        write_raw_bytes(p_mismatch, mismatch);

        const auto soup = atlas_repair::load_mesh(p_mismatch);
        CHECK(soup.provenance.format == "stl_binary_recovered");
        CHECK(soup.provenance.header_count_mismatch);
        CHECK(soup.provenance.declared_triangles == 0);
        CHECK(soup.provenance.stale_tail_bytes == 0);
        CHECK(soup.raw_triangles.size() == tris.size());
        for (size_t i = 0; i < tris.size(); ++i) {
            CHECK(std::memcmp(tris[i].v.data(), soup.raw_triangles[i].v.data(), 36) == 0);
        }
    }

    // Case B: Shorter binary STL written in-place over an older ASCII STL leaving a stale ASCII tail
    // (including "solid " in binary header to ensure ASCII parser doesn't jump to the tail!)
    {
        std::vector<uint8_t> hybrid = raw;
        const char hdr[] = "solid OverwrittenInPlaceWithoutTrunc";
        std::memset(hybrid.data(), 0, 80);
        std::memcpy(hybrid.data(), hdr, sizeof(hdr) - 1);

        const std::string stale_tail =
            "      vertex 99.0 88.0 77.0\n"
            "    endloop\n"
            "  endfacet\n"
            "  facet normal 0 0 1\n"
            "    outer loop\n"
            "      vertex 10 20 30\n"
            "      vertex 40 50 60\n"
            "      vertex 70 80 90\n"
            "    endloop\n"
            "  endfacet\n"
            "endsolid old_ascii_tail\n";
        hybrid.insert(hybrid.end(), stale_tail.begin(), stale_tail.end());

        const auto p_hybrid = tmp.dir / "stale_tail.stl";
        write_raw_bytes(p_hybrid, hybrid);

        const auto soup = atlas_repair::load_mesh(p_hybrid);
        CHECK(soup.provenance.format == "stl_binary_recovered");
        CHECK(!soup.provenance.header_count_mismatch);
        CHECK(soup.provenance.declared_triangles == tris.size());
        CHECK(soup.provenance.stale_tail_bytes == stale_tail.size());
        CHECK(soup.raw_triangles.size() == tris.size());
        for (size_t i = 0; i < tris.size(); ++i) {
            CHECK(std::memcmp(tris[i].v.data(), soup.raw_triangles[i].v.data(), 36) == 0);
        }
    }
}

void test_ascii_stl_including_mod50_collision(const TempDir& tmp) {
    std::string ascii =
        "SOLID PartOne\r\n"
        "  facet normal +0.0 0.0 +1.0e+00\r\n"
        "    outer loop\r\n"
        "      vertex 0.0 0.0 1e-50\r\n"
        "      vertex +1.25 0.0 0.0\r\n"
        "      vertex 0.0 2.5e+00 0.0\r\n"
        "    endloop\r\n"
        "  endfacet\r\n"
        "endsolid PartOne\r\n"
        "solid PartTwo\n"
        "  facet normal 0 0 -1\n"
        "    outer loop\n"
        "      vertex 0 2.5 0\n"
        "      vertex 1.25 0 0\n"
        "      vertex 0 0 -3.0\n"
        "    endloop\n"
        "  endfacet\n"
        "endsolid PartTwo\n";

    // Pad with trailing spaces before final newline so (size - 84) % 50 == 0 intentionally!
    while (ascii.size() < 134 || ((ascii.size() - 84) % 50 != 0)) {
        ascii.push_back(' ');
    }
    CHECK((ascii.size() - 84) % 50 == 0);

    const auto p_ascii = tmp.dir / "padded_ascii.stl";
    write_text_file(p_ascii, ascii);

    const auto soup = atlas_repair::load_mesh(p_ascii);
    CHECK(soup.provenance.format == "stl_ascii");
    CHECK(soup.raw_triangles.size() == 2);
    CHECK(soup.raw_triangles[0].v[0][2] == 0.0f);
    CHECK(soup.raw_triangles[0].v[1][0] == 1.25f);
    CHECK(soup.raw_triangles[0].v[2][1] == 2.5f);
    CHECK(soup.raw_triangles[1].v[2][2] == -3.0f);
}

void test_decimal_number_parsing() {
    using atlas_repair::detail::parse_double;
    using atlas_repair::detail::parse_double_portable;
    using atlas_repair::detail::parse_float32_via_f64;

    struct Case {
        const char* text;
        int consumed; // -1: not a number
        double value;
    };
    const double inf = std::numeric_limits<double>::infinity();
    const Case cases[] = {
        {"1.5", 3, 1.5},          {"-0.0", 4, -0.0},        {"2.5e+00x", 7, 2.5},  {"1e", 1, 1.0},
        {"1e+", 1, 1.0},          {"1.", 2, 1.0},           {".5", 2, 0.5},        {"0x10", 1, 0.0},
        {"1,5", 1, 1.0},          {"12 34", 2, 12.0},       {"1E3", 3, 1000.0},    {"-7.25e-1 ", 8, -0.725},
        {"1.29411757", 10, 1.29411757}, {"1e-50", 5, 1e-50}, {"1e-400", 6, 0.0},   {"1e999", 5, inf},
        {"-1e999", 6, -inf},      {"inf", 3, inf},          {"-Infinity", 9, -inf},
        {".", -1, 0.0},           {"-", -1, 0.0},           {"abc", -1, 0.0},      {"", -1, 0.0},
        {"e5", -1, 0.0},          {"+1", -1, 0.0},
    };
    // Both routes must agree on every platform; only one of them is used in a given build.
    for (int pass = 0; pass < 2; ++pass) {
        for (const Case& c : cases) {
            const char* begin = c.text;
            const char* end = begin + std::strlen(begin);
            double value = 123.0;
            const char* stop = pass == 0 ? parse_double(begin, end, value) : parse_double_portable(begin, end, value);
            if (c.consumed < 0) {
                CHECK(stop == nullptr);
                continue;
            }
            CHECK(stop == begin + c.consumed);
            CHECK(std::bit_cast<uint64_t>(value) == std::bit_cast<uint64_t>(c.value));
        }
    }
    double not_a_number = 0.0;
    const char nan_text[] = "nan";
    CHECK(parse_double(nan_text, nan_text + 3, not_a_number) == nan_text + 3 && std::isnan(not_a_number));
    CHECK(parse_double_portable(nan_text, nan_text + 3, not_a_number) == nan_text + 3 && std::isnan(not_a_number));

    // A number longer than the parser's stack buffer.
    const std::string long_text = "0." + std::string(300, '0') + "125e301";
    double long_value = 0.0;
    CHECK(parse_double_portable(long_text.data(), long_text.data() + long_text.size(), long_value) ==
          long_text.data() + long_text.size());
    CHECK(long_value == 1.25);

    // The leading plus sign and the float32 conversion belong to the wrapper.
    const char plus_text[] = "  +1.29411757 rest";
    const char* p = plus_text;
    float f = 0.0f;
    CHECK(parse_float32_via_f64(p, plus_text + std::strlen(plus_text), f));
    CHECK(std::bit_cast<uint32_t>(f) == 0x3fa5a5a5u);
    CHECK(std::string(p) == " rest");
    const char bad_text[] = "+-1";
    p = bad_text;
    CHECK(!parse_float32_via_f64(p, bad_text + 3, f));
    CHECK(p == bad_text);

    // A locale that writes the decimal point as a comma must not change the result.
    const std::string saved = std::setlocale(LC_NUMERIC, nullptr);
    for (const char* name : {"de_DE.UTF-8", "de_DE.utf8", "fr_FR.UTF-8", "German_Germany.1252", "de-DE"}) {
        if (!std::setlocale(LC_NUMERIC, name)) continue;
        if (std::string(std::localeconv()->decimal_point) == ",") {
            const char text[] = "3.75e1,";
            double value = 0.0;
            CHECK(parse_double(text, text + 7, value) == text + 6 && value == 37.5);
            CHECK(parse_double_portable(text, text + 7, value) == text + 6 && value == 37.5);
            std::cout << "decimal parsing checked under locale " << name << "\n";
            break;
        }
    }
    std::setlocale(LC_NUMERIC, saved.c_str());
}

void test_obj_ngon_negative_indices_and_continuations(const TempDir& tmp) {
    // Tests:
    // - `v x y z`, `v x y z w`, `v x y z r g b` (ZBrush polypaint)
    // - `f` with `v`, `v/vt`, `v//vn`, `v/vt/vn`
    // - Quad (4-gon -> 2 tris) & Pentagon (5-gon -> 3 tris) fan `(v0, vi, vi+1)`
    // - Negative indices (`-1` = last vertex seen BEFORE this `f` line, tested across interleaved `v`/`f`!)
    // - `\` line continuations, `#` comments, `\r\n` CRLF
    const std::string obj_text =
        "# Synthetic test OBJ\r\n"
        "mtllib ignored.mtl\r\n"
        "v 0.0 0.0 0.0\r\n"
        "v +1.0 0.0 0.0 1.0\r\n"
        "v 1.0 1.0 0.0 0.8 0.4 0.2\r\n"
        "v 0.0 1.0 0.0 # inline comment\r\n"
        "vt 0.5 0.5\r\n"
        "vn 0.0 0.0 1.0\r\n"
        "# Quad using negative indices (-4 -3 -2 -1 -> v0, v1, v2, v3) and mixed slash syntax + continuation\r\n"
        "f -4/1 -3//1 \\\r\n"
        "  -2/1/1 -1\r\n"
        "# Interleaved extra vertices after first face (proves -1 means last vertex seen so far!)\r\n"
        "v 2.0 0.5 0.0\r\n"
        "v 1.5 1.5 0.0\r\n"
        "# Pentagon (1 2 5 6 3) -> 3 fan triangles: (0,1,4), (0,4,5), (0,5,2)\r\n"
        "f 1 2/1 5//1 6/1/1 -4\r\n";

    const auto p_obj = tmp.dir / "mesh.OBJ";
    write_text_file(p_obj, obj_text);

    const auto soup = atlas_repair::load_mesh(p_obj);
    CHECK(soup.provenance.format == "obj");
    CHECK(soup.raw_triangles.size() == 5); // 2 from quad + 3 from pentagon

    // Quad fan: (v0, v1, v2) and (v0, v2, v3)
    CHECK(soup.raw_triangles[0].v[0] == (std::array<float, 3>{0.0f, 0.0f, 0.0f}));
    CHECK(soup.raw_triangles[0].v[1] == (std::array<float, 3>{1.0f, 0.0f, 0.0f}));
    CHECK(soup.raw_triangles[0].v[2] == (std::array<float, 3>{1.0f, 1.0f, 0.0f}));

    CHECK(soup.raw_triangles[1].v[0] == (std::array<float, 3>{0.0f, 0.0f, 0.0f}));
    CHECK(soup.raw_triangles[1].v[1] == (std::array<float, 3>{1.0f, 1.0f, 0.0f}));
    CHECK(soup.raw_triangles[1].v[2] == (std::array<float, 3>{0.0f, 1.0f, 0.0f}));

    // Pentagon fan last triangle: (v0, v5, v2) since -4 with 6 vertices seen so far = index 2!
    CHECK(soup.raw_triangles[4].v[0] == (std::array<float, 3>{0.0f, 0.0f, 0.0f}));
    CHECK(soup.raw_triangles[4].v[1] == (std::array<float, 3>{1.5f, 1.5f, 0.0f}));
    CHECK(soup.raw_triangles[4].v[2] == (std::array<float, 3>{1.0f, 1.0f, 0.0f}));
}

void test_invalid_inputs_rejected(const TempDir& tmp) {
    // 1. Unsupported extension
    const auto p_ply = tmp.dir / "foo.ply";
    write_text_file(p_ply, "ply\n");
    CHECK_THROWS(atlas_repair::load_mesh(p_ply), std::runtime_error);

    // 2. Empty STL / 0-triangle binary STL
    const auto p_empty_stl = tmp.dir / "empty.stl";
    write_text_file(p_empty_stl, "");
    CHECK_THROWS(atlas_repair::load_mesh(p_empty_stl), std::runtime_error);

    std::vector<uint8_t> zero_tri_stl(84, 0);
    const auto p_zero_stl = tmp.dir / "zero.stl";
    write_raw_bytes(p_zero_stl, zero_tri_stl);
    CHECK_THROWS(atlas_repair::load_mesh(p_zero_stl), std::runtime_error);

    // 3. Binary STL with NaN vertex coordinate
    auto nan_tris = make_tetrahedron_with_special_floats();
    nan_tris[1].v[2][0] = std::numeric_limits<float>::quiet_NaN();
    const auto p_nan_stl = tmp.dir / "nan.stl";
    atlas_repair::write_binary_stl(p_nan_stl, nan_tris);
    CHECK_THROWS(atlas_repair::load_mesh(p_nan_stl), std::runtime_error);

    // 4. OBJ with out-of-bounds index & 0-triangle OBJ
    const auto p_oob_obj = tmp.dir / "oob.obj";
    write_text_file(p_oob_obj, "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 4\n");
    CHECK_THROWS(atlas_repair::load_mesh(p_oob_obj), std::runtime_error);

    const auto p_nofaces_obj = tmp.dir / "nofaces.obj";
    write_text_file(p_nofaces_obj, "v 0 0 0\nv 1 0 0\nv 0 1 0\n");
    CHECK_THROWS(atlas_repair::load_mesh(p_nofaces_obj), std::runtime_error);
}

} // namespace

int main() {
    TempDir tmp;
    test_mode_parsing();
    test_sha256_and_filesize(tmp);
    test_binary_stl_roundtrip_bit_identity(tmp);
    test_malformed_binary_stl_recovery(tmp);
    test_ascii_stl_including_mod50_collision(tmp);
    test_decimal_number_parsing();
    test_obj_ngon_negative_indices_and_continuations(tmp);
    test_invalid_inputs_rejected(tmp);
    std::cout << "[test_io] passed\n";
    return 0;
}

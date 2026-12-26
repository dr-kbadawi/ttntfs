// SPDX-License-Identifier: GPL-2.0
//
// The translation tables are hand-written. A translation that drops or mistypes
// a format specifier would make String(format:) read a missing argument or show
// a literal "%lld", so each table is checked against itself and against the
// English keys it translates. The file is read from the source tree on
// purpose: the test bundle carries no localization resources, because the
// other tests assert the English source strings.

import XCTest

final class LocalizationTests: XCTestCase {
    private static let localizationURL = URL(fileURLWithPath: #filePath)
        .deletingLastPathComponent()        // NTFSTests
        .deletingLastPathComponent()        // fskit
        .appendingPathComponent("Shared/Localization")

    /// Every language that ships: one Localizable.strings per .lproj.
    private static let languages = ["pt-BR", "zh-Hans"]

    private static func tableURL(_ language: String) -> URL {
        localizationURL.appendingPathComponent("\(language).lproj/Localizable.strings")
    }

    private func loadTable(_ language: String) throws -> [String: String] {
        let url = Self.tableURL(language)
        let data = try Data(contentsOf: url)
        let plist = try PropertyListSerialization.propertyList(from: data, format: nil)
        return try XCTUnwrap(plist as? [String: String], "\(url.path) is not a strings table")
    }

    /// A new .lproj that is not in `languages` would go unchecked.
    func testEveryShippedLanguageIsChecked() throws {
        let found = try FileManager.default.contentsOfDirectory(atPath: Self.localizationURL.path)
            .filter { $0.hasSuffix(".lproj") }
            .map { String($0.dropLast(".lproj".count)) }
            .sorted()
        XCTAssertEqual(found, Self.languages)
    }

    func testTableIsPresentAndEveryValueIsTranslated() throws {
        for language in Self.languages {
            let table = try loadTable(language)
            XCTAssertGreaterThan(table.count, 100, language)
            for (key, value) in table {
                XCTAssertFalse(value.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty,
                               "\(language): empty translation for: \(key)")
            }
        }
    }

    func testNoKeyIsDefinedTwice() throws {
        for language in Self.languages {
            let text = try String(contentsOf: Self.tableURL(language), encoding: .utf8)
            let re = try NSRegularExpression(pattern: #"(?m)^"((?:[^"\\]|\\.)*)"\s*="#)
            let ns = text as NSString
            var seen: [String: Int] = [:]
            for m in re.matches(in: text, range: NSRange(location: 0, length: ns.length)) {
                seen[ns.substring(with: m.range(at: 1)), default: 0] += 1
            }
            XCTAssertEqual(seen.filter { $0.value > 1 }.keys.sorted(), [],
                           "\(language): a key defined twice: only the last definition would be used")
        }
    }

    /// Placeholders in the translation must match the key, in order. Length
    /// modifiers are ignored: Swift's Int needs %lld where C's uint32_t uses %u.
    func testPlaceholdersMatchTheKey() throws {
        for language in Self.languages {
            for (key, value) in try loadTable(language) {
                XCTAssertEqual(placeholders(key), placeholders(value),
                               "\(language): placeholders differ for: \(key)")
            }
        }
    }

    /// The tables translate the same strings, so neither falls back to English
    /// for something the other covers.
    func testTablesHaveTheSameKeys() throws {
        let reference = Set(try loadTable(Self.languages[0]).keys)
        for language in Self.languages.dropFirst() {
            let keys = Set(try loadTable(language).keys)
            XCTAssertEqual(keys.subtracting(reference).sorted(), [], "only in \(language)")
            XCTAssertEqual(reference.subtracting(keys).sorted(), [], "missing from \(language)")
        }
    }

    /// The keys for text every user sees on a normal launch.
    func testCoreKeysExist() throws {
        for language in Self.languages {
            let table = try loadTable(language)
            for key in ["Cancel", "Settings", "Quit", "Mount", "Eject", "Try Again",
                        "Mounted read-only.", "No NTFS volumes or partitions found"] {
                XCTAssertNotNil(table[key], "\(language): missing translation for: \(key)")
            }
        }
    }

    /// The C core copies these into a fixed-size field and cuts what does not
    /// fit, in the middle of a word or even of a letter.
    func testJournalStatesFitTheirField() throws {
        let field = MemoryLayout.size(ofValue: ntfs_logfile_analysis().state)
        for language in Self.languages {
            let table = try loadTable(language)
            for key in ["empty (never written)", "clean", "dirty (replay needed)", "chkdsk in progress",
                        "no usable restart page", "unsupported version", "unrecognised"] {
                let text = try XCTUnwrap(table[key], "\(language): missing translation for: \(key)")
                XCTAssertLessThan(text.utf8.count, field, "\(language): \(text)")
            }
        }
    }

    private func placeholders(_ s: String) -> [String] {
        let pattern = #"%(?:%|[-+ #0]*\d*(?:\.\d+)?(?:hh|h|ll|l|z|t|j)?[diuoxXfFeEgGaAcspn@])"#
        guard let re = try? NSRegularExpression(pattern: pattern) else { return [] }
        let ns = s as NSString
        return re.matches(in: s, range: NSRange(location: 0, length: ns.length)).map {
            ns.substring(with: $0.range)
                .replacingOccurrences(of: "ll", with: "")
                .replacingOccurrences(of: "hh", with: "")
        }
    }
}

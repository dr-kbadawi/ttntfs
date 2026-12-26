// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 TechTag GmbH

import FSKit
import XCTest

/// `st_flags`: what an item reports, and what chflags(2) may change on the disk.
///
/// Windows marks the root folder of every NTFS volume hidden and system. The
/// root's flags are the mount point's, and Finder leaves a hidden mount point
/// off the Desktop (finding 36, issue #7).
final class FileFlagsTests: XCTestCase {
    /// The root folder as Windows and mkntfs format it: 0x26.
    private let windowsRoot = NTFS_FILE_ATTR_HIDDEN | NTFS_FILE_ATTR_SYSTEM | NTFS_FILE_ATTR_ARCHIVE
    private let hidden = UInt32(UF_HIDDEN)

    private func reportedFlags(_ fileAttributes: UInt32, inode: UInt64) -> UInt32 {
        var a = ntfs_attr()
        a.type = Int32(NTFS_ITEM_DIR.rawValue)
        a.file_attributes = fileAttributes
        let out = FSItem.Attributes()
        fillAttributes(out, from: a, fileID: NTFSItem.identifier(forInode: inode), parentID: .rootDirectory)
        return out.flags
    }

    func testTheRootFolderIsNeverHidden() {
        XCTAssertEqual(reportedFlags(windowsRoot, inode: NTFSItem.rootInode), 0)
        XCTAssertEqual(reportedFlags(NTFS_FILE_ATTR_SYSTEM, inode: NTFSItem.rootInode), 0)
    }

    func testAnyOtherHiddenItemIs() {
        XCTAssertEqual(reportedFlags(NTFS_FILE_ATTR_HIDDEN, inode: 64), hidden)
        XCTAssertEqual(reportedFlags(windowsRoot, inode: 64), hidden)
        XCTAssertEqual(reportedFlags(NTFS_FILE_ATTR_ARCHIVE, inode: 64), 0)
    }

    /// What the root reports is not what the disk holds, so writing the
    /// reported flags back must not clear Windows' bit.
    func testFlagsSetOnTheRootFolderDoNotReachTheDisk() {
        for flags in [0, hidden] {
            XCTAssertEqual(fileAttributes(windowsRoot, applyingBSDFlags: flags, isRoot: true), windowsRoot)
            XCTAssertEqual(fileAttributes(NTFS_FILE_ATTR_SYSTEM, applyingBSDFlags: flags, isRoot: true),
                           NTFS_FILE_ATTR_SYSTEM)
        }
    }

    func testFlagsSetElsewhereChangeOnlyTheHiddenBit() {
        XCTAssertEqual(fileAttributes(NTFS_FILE_ATTR_ARCHIVE, applyingBSDFlags: hidden, isRoot: false),
                       NTFS_FILE_ATTR_ARCHIVE | NTFS_FILE_ATTR_HIDDEN)
        XCTAssertEqual(fileAttributes(windowsRoot, applyingBSDFlags: 0, isRoot: false),
                       NTFS_FILE_ATTR_SYSTEM | NTFS_FILE_ATTR_ARCHIVE)
    }
}

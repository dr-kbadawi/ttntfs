// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 TechTag GmbH
//
// Every NTFS partition on the machine, mounted or not, so the app can show them
// all and let the user decide. `getmntinfo` only knows about volumes that are
// already mounted, which leaves out exactly the ones a user might want to do
// something about — an NTFS partition macOS declined to mount, a Windows
// recovery partition, a volume another driver took.
//
// Partitions come from IOKit (every leaf IOMedia), mount state from
// `getmntinfo`, and "is this one ours" from the extension's open block device.
//
// What counts as an NTFS partition here is the partition *type*, which is all
// that is knowable without reading the disk — and reading a raw device needs
// root, which this app deliberately does not have. So this is a list of
// candidates: mounting one is how you find out. A candidate that turns out not
// to be NTFS simply fails to mount, which is reported rather than hidden.

import Foundation
import IOKit
import DiskArbitration

struct Partition: Identifiable, Equatable {
    let bsdName: String                 // disk6s3
    let content: String                 // partition type: a GPT GUID, or an MBR hint
    let size: UInt64
    let mediaWritable: Bool
    /// IOKit's registry entry ID for this media, which is new every time the
    /// device is attached. BSD names are recycled -- unplug a disk and the next
    /// one plugged in is disk6 again -- so anything remembered about "disk6"
    /// has to be checked against this or it silently transfers to a different
    /// piece of hardware.
    var attachmentID: UInt64 = 0

    var mountPoint: String?
    var fsType: String?                 // as the kernel reports it, once mounted
    /// True when the kernel mounted it read-only *or* our driver is refusing
    /// writes in software.
    var mountedReadOnly: Bool = false
    /// Why, when our driver decided it. Empty when read/write.
    var readOnlyReason: String = ""
    /// The same reason as the core's enum ntfs_ro_reason; 0 when read/write.
    var roReason: Int = 0
    var logfileClean: Bool = true
    /// Windows has a suspended session saved on this volume (Fast Startup).
    /// Writing to it would corrupt the filesystem when Windows resumes, so the
    /// driver refuses until the saved session is discarded.
    var hibernated: Bool = false
    /// What replaying the journal would do, when that is why it is read-only.
    var journalSummary: String = ""
    /* Work a replay would actually do; -1 unknown. See MountStatus. */
    var journalPendingOps: Int = -1
    var servedByOurDriver: Bool = false

    var id: String { bsdName }
    var device: String { "/dev/" + bsdName }

    /// The physical disk this partition lives on: disk6s3 -> disk6. Ejecting
    /// safely means detaching that, not just unmounting one partition of it.
    var wholeDisk: String {
        if let r = bsdName.range(of: "^disk[0-9]+", options: .regularExpression) {
            return String(bsdName[r])
        }
        return bsdName
    }
    var isMounted: Bool { mountPoint != nil }

    /// Display name: the volume name when mounted, otherwise the device.
    var displayName: String {
        if let mountPoint { return (mountPoint as NSString).lastPathComponent }
        return bsdName
    }

    var sizeDescription: String {
        ByteCountFormatter.string(fromByteCount: Int64(size), countStyle: .file)
    }

    /// Partition types that can hold NTFS. Matching the type is the most we can
    /// do without reading the disk; see the note at the top of the file.
    static let ntfsPartitionTypes: Set<String> = [
        "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7",   // GPT Microsoft Basic Data
        "DE94BBA4-06D1-4D40-A16A-BFD50179D6AC",   // GPT Windows Recovery
        "WINDOWS_NTFS",                            // MBR type 0x07, as Apple names it
    ]

    var couldBeNTFS: Bool {
        if let fsType { return fsType == "ntfs" || fsType == "ttntfs" }
        return Self.ntfsPartitionTypes.contains(content.uppercased())
    }

    /// Read-only because the journal is unclean, which replay could clear.
    var journalBlocked: Bool { !journalSummary.isEmpty && mountedReadOnly && !hibernated }

    /// Read-only for the dirty mark alone, which Mount R/W Anyway can
    /// clear. The core checks NTFS_RO_DIRTY (3) after every other reason, so it
    /// means the mark is the only one; the other two tests guard against a
    /// status file from an extension that ranked the reasons otherwise.
    var dirtyBlocked: Bool {
        mountedReadOnly && roReason == 3 && !hibernated && logfileClean
    }

    /// Mounted by something other than us — offer to take it over.
    var heldByAnotherDriver: Bool { isMounted && !servedByOurDriver }
}

@MainActor
final class DiskInventory: ObservableObject {
    @Published private(set) var partitions: [Partition] = []
    /// A message about one volume, shown in that volume's row. Nothing here is
    /// shown generically: an action taken on a disk reports next to that disk.
    @Published private(set) var note: Note?

    /// Whether a message reports something achieved or something wrong. The
    /// menu colours them differently: a result the user acted for should be
    /// visible, not another line of grey text.
    enum NoteKind: Equatable { case good, problem }

    struct Note: Equatable {
        let bsdName: String
        let text: String
        var kind: NoteKind = .problem
        /// The attachment this was said about; see Partition.attachmentID.
        var attachmentID: UInt64 = 0
    }

    /// A message about a whole disk rather than one volume, shown with its
    /// eject control.
    @Published private(set) var noteForDisk: DiskNote?

    struct DiskNote: Equatable {
        let wholeDisk: String
        let text: String
        var kind: NoteKind = .problem
        /// The attachment this was said about; see Partition.attachmentID.
        var attachmentID: UInt64 = 0
    }
    /// An operation is in flight. The UI disables its buttons: pressing Remount
    /// again mid-handover starts a second unmount/mount race against the first,
    /// which is how a volume ends up unmounted with an error on screen.
    @Published private(set) var busy = false
    /// Physical disks with at least one volume still mounted, counting volumes
    /// that are not NTFS. Nothing to eject when a disk is not in here.
    @Published private(set) var disksWithMountedVolumes: Set<String> = []
    /// The menu's one-time line asking for a GitHub star is due. See StarLine.
    @Published private(set) var starLineDue = StarLine.isDue()

    private var session: DASession?
    private var timer: Timer?

    /// Poll: partitions appear and disappear with cables, and another driver can
    /// take or release a volume without telling us.
    func start() {
        guard timer == nil else { return }
        refresh()
        timer = Timer.scheduledTimer(withTimeInterval: 2, repeats: true) { [weak self] _ in
            Task { @MainActor in self?.refresh() }
        }
    }

    init() {
        session = DASessionCreate(kCFAllocatorDefault)
        if let session { DASessionSetDispatchQueue(session, .main) }
    }

    private func setNote(_ partition: Partition, _ text: String, _ kind: NoteKind = .problem) {
        note = Note(bsdName: partition.bsdName, text: text, kind: kind,
                    attachmentID: partition.attachmentID)
    }

    /// The attachment identity of a whole disk, taken from any partition on it.
    private func attachment(ofDisk wholeDisk: String) -> UInt64 {
        partitions.first { $0.wholeDisk == wholeDisk }?.attachmentID ?? 0
    }

    func refresh() {
        // Attach mount state before filtering. A whole-disk volume — an attached
        // image, or a disk formatted without a partition table — carries no
        // partition type at all, so the only thing that identifies it as NTFS is
        // the filesystem the kernel reports once it is mounted.
        var found = Self.leafPartitions()
        let mounts = Self.mountTable()
        // Our driver enforces read-only in software (EROFS per operation) when a
        // volume is dirty, hibernated or has an unclean journal -- FSKit has no
        // way to flip MNT_RDONLY after load -- so the kernel still reports the
        // mount as read/write. The extension's own status file is the only place
        // that truth exists, and without it the app would cheerfully claim a
        // volume is writable when every write will fail.
        let status = MountStatus.readAll()
        for index in found.indices {
            if let m = mounts[found[index].bsdName] {
                found[index].mountPoint = m.mountPoint
                found[index].fsType = m.fsType
                found[index].mountedReadOnly = m.readOnly
            }
            if let s = status[found[index].bsdName] {
                if s.readOnly {
                    found[index].mountedReadOnly = true
                    found[index].readOnlyReason = s.roReasonText
                    found[index].roReason = s.roReason
                }
                found[index].logfileClean = s.logfileClean
                found[index].hibernated = s.hibernated
                found[index].journalSummary = s.journalSummary
                found[index].journalPendingOps = s.journalPendingOps
            }
            found[index].servedByOurDriver = ModuleEnabler.deviceIsServedByModule(found[index].device)
        }
        // Keep only NTFS-capable partitions; a mounted exFAT volume that merely
        // sits on a Microsoft Basic Data partition is not ours to touch.
        found = found.filter { partition in
            if let fs = partition.fsType { return fs == "ntfs" || fs == "ttntfs" }
            return partition.couldBeNTFS
        }
        found.sort { $0.bsdName.localizedStandardCompare($1.bsdName) == .orderedAscending }
        if found != partitions { partitions = found }
        // Counts towards the star line, and notices when the link in
        // Settings › About has retired it. See StarLine.
        let due = StarLine.poll(found)
        if due != starLineDue { starLineDue = due }

        let mountedDisks = Set(mounts.keys.compactMap { bsd -> String? in
            guard let r = bsd.range(of: "^disk[0-9]+", options: .regularExpression) else { return nil }
            return String(bsd[r])
        })
        if mountedDisks != disksWithMountedVolumes { disksWithMountedVolumes = mountedDisks }

        // "Safe to unplug" stops being true the moment something is mounted
        // again, and a per-volume result stops applying once that volume's
        // mount state changes. Drop them rather than leave a stale claim.
        if let disk = noteForDisk, disk.kind == .good, mountedDisks.contains(disk.wholeDisk) {
            noteForDisk = nil
        }
        if let n = note, let p = found.first(where: { $0.bsdName == n.bsdName }) {
            if (n.kind == .good) != p.isMounted { note = nil }
        }

        if let disk = noteForDisk,
           Self.diskNoteHasExpired(wholeDisk: disk.wholeDisk, attachmentID: disk.attachmentID, in: found) {
            noteForDisk = nil
        }
        if let n = note,
           Self.noteHasExpired(bsdName: n.bsdName, attachmentID: n.attachmentID, in: found) {
            note = nil
        }
    }

    // A result describes one attachment of one disk. Unplugging ends it, and
    // BSD names are recycled, so the next disk plugged in is disk6 too: an
    // eject failure shown for the disk that had just been removed reappeared,
    // unchanged, against the disk that replaced it. A note expires as soon as
    // its disk is gone or a different attachment wears its name.
    //
    // Pure and static so it can be tested without IOKit; see NTFSTests.

    /// Whether a per-volume note no longer describes what is on the machine.
    nonisolated static func noteHasExpired(bsdName: String, attachmentID: UInt64,
                                           in partitions: [Partition]) -> Bool {
        hasExpired(attachmentID, partitions.first { $0.bsdName == bsdName })
    }

    /// The same for a whole-disk note, which is matched by the disk a partition
    /// lives on: the eject note is about disk6, the partitions are disk6s1...
    nonisolated static func diskNoteHasExpired(wholeDisk: String, attachmentID: UInt64,
                                               in partitions: [Partition]) -> Bool {
        hasExpired(attachmentID, partitions.first { $0.wholeDisk == wholeDisk })
    }

    private nonisolated static func hasExpired(_ attachmentID: UInt64, _ current: Partition?) -> Bool {
        guard let current else { return true }        // the disk is gone
        // attachmentID 0 means the note was made before we knew one. Keeping
        // such a note is the lenient choice, and the only one available: with
        // nothing to compare, "same disk" cannot be decided.
        return attachmentID != 0 && current.attachmentID != attachmentID
    }

    // MARK: Star line

    /// The link was clicked or the line dismissed: either way it is gone for good.
    func retireStarLine() {
        StarLine.retire()
        starLineDue = false
    }

    // MARK: Actions

    func mount(_ partition: Partition) async {
        guard !busy else { return }
        busy = true
        note = nil
        defer { busy = false }
        if let problem = await mountQuietly(partition) {
            setNote(partition, L("Could not be mounted: %@. It may not contain NTFS, or may need repair in Windows.", problem))
        }
        refresh()
    }

    /// Mount, reporting the reason rather than narrating it. Used by the
    /// hand-over, which decides for itself what is worth telling the user.
    private func mountQuietly(_ partition: Partition) async -> String? {
        guard let session,
              let disk = DADiskCreateFromBSDName(kCFAllocatorDefault, session, partition.device) else {
            return L("no such device")
        }
        let problem = await withCheckedContinuation { (c: CheckedContinuation<String?, Never>) in
            DADiskMount(disk, nil, DADiskMountOptions(kDADiskMountOptionDefault), { _, dissenter, ctx in
                let box = Unmanaged<Continuation>.fromOpaque(ctx!).takeRetainedValue()
                box.resume(DiskInventory.describe(dissenter))
            }, Unmanaged.passRetained(Continuation(c)).toOpaque())
        }
        try? await Task.sleep(for: .milliseconds(400))
        return problem
    }

    private func unmountQuietly(_ partition: Partition) async -> String? {
        guard let session,
              let disk = DADiskCreateFromBSDName(kCFAllocatorDefault, session, partition.device) else {
            return L("no such device")
        }
        let problem = await withCheckedContinuation { (c: CheckedContinuation<String?, Never>) in
            DADiskUnmount(disk, DADiskUnmountOptions(kDADiskUnmountOptionDefault), { _, dissenter, ctx in
                let box = Unmanaged<Continuation>.fromOpaque(ctx!).takeRetainedValue()
                box.resume(DiskInventory.describe(dissenter))
            }, Unmanaged.passRetained(Continuation(c)).toOpaque())
        }
        try? await Task.sleep(for: .milliseconds(300))
        return problem
    }

    /// Discard the saved Windows session and hand the volume back read-write.
    /// The request is left for the extension to consume at mount time — it is
    /// the only thing holding the volume's write path open — and the volume is
    /// then remounted so that mount actually happens.
    func discardHibernation(_ partition: Partition) async {
        note = nil
        let store = SharedSettings.store
        var pending = store.stringArray(forKey: SharedSettings.pendingHibernationDiscard) ?? []
        if !pending.contains(partition.bsdName) { pending.append(partition.bsdName) }
        store.set(pending, forKey: SharedSettings.pendingHibernationDiscard)

        busy = true
        _ = await unmountQuietly(partition)
        if let problem = await mountQuietly(partition) {
            setNote(partition, L("Could not be mounted: %@", problem))
        }
        busy = false
        refresh()
        if let now = partitions.first(where: { $0.bsdName == partition.bsdName }), now.mountedReadOnly {
            setNote(partition, L("Still read-only: %@", now.readOnlyReason))
        }
    }

    /// Clear the dirty mark and hand the volume back read-write. Reached only
    /// through a confirmation that says what is at risk; the request is one-shot
    /// and consumed by the extension at mount, like the hibernation discard.
    func mountReadWriteAnyway(_ partition: Partition) async {
        note = nil
        let store = SharedSettings.store
        /*
         * The consent is for this disk and this attempt. BSD names are reused,
         * so a request left behind by a failed attempt could clear the mark of
         * the next disk to get the same name: it is withdrawn when the attempt
         * ends, whether the extension took it or not.
         */
        func withdraw() {
            let left = (store.stringArray(forKey: SharedSettings.pendingDirtyClear) ?? [])
                .filter { $0 != partition.bsdName }
            store.set(left, forKey: SharedSettings.pendingDirtyClear)
        }
        var pending = store.stringArray(forKey: SharedSettings.pendingDirtyClear) ?? []
        if !pending.contains(partition.bsdName) { pending.append(partition.bsdName) }
        store.set(pending, forKey: SharedSettings.pendingDirtyClear)

        busy = true
        if let problem = await unmountQuietly(partition) {
            withdraw()
            busy = false
            refresh()
            setNote(partition, L("Could not be unmounted: %@", problem))
            return
        }
        if let problem = await mountQuietly(partition) {
            setNote(partition, L("Could not be mounted: %@", problem))
        }
        withdraw()
        busy = false
        refresh()
        if let now = partitions.first(where: { $0.bsdName == partition.bsdName }) {
            if now.mountedReadOnly {
                setNote(partition, L("Still read-only: %@", now.readOnlyReason))
            } else {
                setNote(partition, L("Now read/write."), .good)
            }
        }
    }

    /// Hand a volume held by another driver over to ours.
    ///
    /// Disk Arbitration only chooses a module when it probes, and it probes on
    /// mount, so the only way to take a volume over is to unmount and mount it
    /// again. That is not reliable first time: fskitd caches a module instance,
    /// and when that process is gone it fails the probe outright ("invalid
    /// destination port", status 0x1003) instead of relaunching, so Apple's
    /// driver wins the round. The next attempt succeeds because the failure
    /// itself makes fskitd start a fresh instance.
    ///
    /// So this retries, and above all never leaves the volume unmounted: a
    /// failed hand-over must end with the disk back in Finder, even if another
    /// driver is serving it.
    func handOver(_ partition: Partition) async {
        guard !busy else { return }
        busy = true
        note = nil
        defer { busy = false }

        for attempt in 1...3 {
            if let problem = await unmountQuietly(partition) {
                setNote(partition, L("Could not be ejected: %@. Something may still be using it.", problem))
                await ensureMounted(partition)
                return
            }
            if let problem = await mountQuietly(partition) {
                setNote(partition, L("Could not be mounted: %@", problem))
                await ensureMounted(partition)
                return
            }
            // The mount call has already returned, so Disk Arbitration has
            // finished probing and the winner is decided; this only waits for
            // the module to open the device, which is immediate.
            if await waitUntilOurs(partition, timeout: .milliseconds(1500)) {
                refresh()
                return                                    // ours now; nothing to say
            }
            if attempt == 3 {
                setNote(partition, L("Still served by the system. It is mounted and usable read-only; unplug and reconnect it to try again."))
            }
        }
        await ensureMounted(partition)
        refresh()
    }

    /// Every volume another driver holds, handed over one at a time. Not used
    /// by the menu -- each row offers its own hand-over, so an action always
    /// sits next to the volume it affects -- but kept for scripted use.
    func handOverAll() async {
        for partition in partitions where partition.heldByAnotherDriver {
            await handOver(partition)
        }
    }

    /// Leave the disk mounted whoever ends up serving it. A hand-over that
    /// fails must not cost the user access to their files.
    private func ensureMounted(_ partition: Partition) async {
        refresh()
        guard let now = partitions.first(where: { $0.bsdName == partition.bsdName }), !now.isMounted else { return }
        _ = await mountQuietly(partition)
        refresh()
    }

    private func waitUntilOurs(_ partition: Partition, timeout: Duration) async -> Bool {
        let deadline = ContinuousClock.now.advanced(by: timeout)
        while ContinuousClock.now < deadline {
            if ModuleEnabler.deviceIsServedByModule(partition.device) { return true }
            try? await Task.sleep(for: .milliseconds(250))
        }
        return false
    }

    /// Replay the journal and remount. This writes to the filesystem using an
    /// on-disk layout that has never been checked against a journal Windows
    /// wrote, so it is only ever reached through an explicit confirmation that
    /// says so. The request is one-shot and consumed by the extension at mount.
    func replayJournal(_ partition: Partition) async {
        guard !busy else { return }
        busy = true
        note = nil
        defer { busy = false }

        let store = SharedSettings.store
        var pending = store.stringArray(forKey: SharedSettings.pendingJournalReplay) ?? []
        if !pending.contains(partition.bsdName) { pending.append(partition.bsdName) }
        store.set(pending, forKey: SharedSettings.pendingJournalReplay)

        _ = await unmountQuietly(partition)
        if let problem = await mountQuietly(partition) {
            setNote(partition, L("Could not be mounted: %@", problem))
        }
        refresh()
        if let now = partitions.first(where: { $0.bsdName == partition.bsdName }) {
            if now.mountedReadOnly {
                setNote(partition, L("Still read-only. %@", now.journalSummary.isEmpty ? now.readOnlyReason : now.journalSummary))
            } else {
                setNote(partition, L("Now read/write."), .good)
            }
        }
    }

    /// Unmount every volume on a physical disk and detach it, which is what
    /// "safe to remove" means: ejecting one partition leaves the others mounted
    /// and the device still powered, and pulling the cable then risks the
    /// volumes that were still live. Includes volumes that are not NTFS and so
    /// are not otherwise listed here -- they are still on the same cable.
    func ejectDisk(_ wholeDisk: String) async {
        guard !busy else { return }
        busy = true
        noteForDisk = nil
        defer { busy = false }

        for volume in Self.mountedVolumes(onDisk: wholeDisk) {
            if let problem = await unmountDevice(volume) {
                noteForDisk = DiskNote(wholeDisk: wholeDisk,
                                       text: L("%@ could not be ejected: %@. Something is still using it.",
                                          (volume as NSString).lastPathComponent, problem),
                                       attachmentID: attachment(ofDisk: wholeDisk))
                refresh()
                return
            }
        }
        if let problem = await ejectDevice(wholeDisk) {
            noteForDisk = DiskNote(wholeDisk: wholeDisk,
                                   text: L("Volumes were ejected but the disk could not be detached: %@", problem),
                                   attachmentID: attachment(ofDisk: wholeDisk))
        } else {
            noteForDisk = DiskNote(wholeDisk: wholeDisk, text: L("Safe to unplug."), kind: .good,
                                   attachmentID: attachment(ofDisk: wholeDisk))
        }
        refresh()
    }

    /// Mounted volumes on this physical disk, whatever their filesystem.
    private static func mountedVolumes(onDisk wholeDisk: String) -> [String] {
        mountTable().keys
            .filter { $0 == wholeDisk || $0.hasPrefix(wholeDisk + "s") }
            .map { "/dev/" + $0 }
            .sorted()
    }

    private func unmountDevice(_ device: String) async -> String? {
        guard let session,
              let disk = DADiskCreateFromBSDName(kCFAllocatorDefault, session, device) else {
            return L("no such device")
        }
        let problem = await withCheckedContinuation { (c: CheckedContinuation<String?, Never>) in
            DADiskUnmount(disk, DADiskUnmountOptions(kDADiskUnmountOptionDefault), { _, dissenter, ctx in
                let box = Unmanaged<Continuation>.fromOpaque(ctx!).takeRetainedValue()
                box.resume(DiskInventory.describe(dissenter))
            }, Unmanaged.passRetained(Continuation(c)).toOpaque())
        }
        try? await Task.sleep(for: .milliseconds(300))
        return problem
    }

    /// Detach the device itself, so the enclosure can be unplugged.
    private func ejectDevice(_ wholeDisk: String) async -> String? {
        guard let session,
              let disk = DADiskCreateFromBSDName(kCFAllocatorDefault, session, "/dev/" + wholeDisk) else {
            return L("no such device")
        }
        return await withCheckedContinuation { (c: CheckedContinuation<String?, Never>) in
            DADiskEject(disk, DADiskEjectOptions(kDADiskEjectOptionDefault), { _, dissenter, ctx in
                let box = Unmanaged<Continuation>.fromOpaque(ctx!).takeRetainedValue()
                box.resume(DiskInventory.describe(dissenter))
            }, Unmanaged.passRetained(Continuation(c)).toOpaque())
        }
    }

    func unmount(_ partition: Partition) async {
        guard !busy else { return }
        busy = true
        note = nil
        defer { busy = false }
        if let problem = await unmountQuietly(partition) {
            setNote(partition, L("Could not be ejected: %@. Something may still be using it.", problem))
        }
        refresh()
    }

    fileprivate final class Continuation {
        private let c: CheckedContinuation<String?, Never>
        init(_ c: CheckedContinuation<String?, Never>) { self.c = c }
        func resume(_ v: String?) { c.resume(returning: v) }
    }

    fileprivate static func describe(_ dissenter: DADissenter?) -> String? {
        guard let dissenter else { return nil }
        if let reason = DADissenterGetStatusString(dissenter) as String? { return reason }
        return String(format: L("error 0x%08X"), DADissenterGetStatus(dissenter))
    }

    // MARK: System queries

    /// Every leaf IOMedia, which is every partition plus any whole disk that
    /// carries a filesystem directly.
    private static func leafPartitions() -> [Partition] {
        var iterator: io_iterator_t = 0
        guard IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOMedia"), &iterator) == KERN_SUCCESS
        else { return [] }
        defer { IOObjectRelease(iterator) }

        var out: [Partition] = []
        while case let service = IOIteratorNext(iterator), service != 0 {
            defer { IOObjectRelease(service) }
            func property<T>(_ key: String, as: T.Type) -> T? {
                IORegistryEntryCreateCFProperty(service, key as CFString, kCFAllocatorDefault, 0)?
                    .takeRetainedValue() as? T
            }
            guard property("Leaf", as: Bool.self) == true,
                  let bsd = property("BSD Name", as: String.self) else { continue }
            var entryID: UInt64 = 0
            IORegistryEntryGetRegistryEntryID(service, &entryID)
            out.append(Partition(bsdName: bsd,
                                 content: property("Content", as: String.self) ?? "",
                                 size: property("Size", as: UInt64.self) ?? 0,
                                 mediaWritable: property("Writable", as: Bool.self) ?? false,
                                 attachmentID: entryID))
        }
        return out
    }

    private struct MountInfo { let mountPoint: String; let fsType: String; let readOnly: Bool }

    private static func mountTable() -> [String: MountInfo] {
        var buffer: UnsafeMutablePointer<statfs>?
        let count = getmntinfo(&buffer, MNT_NOWAIT)
        guard count > 0, let buffer else { return [:] }
        var table: [String: MountInfo] = [:]
        for i in 0..<Int(count) {
            var entry = buffer[i]
            func string(_ field: inout some Any) -> String {
                withUnsafeBytes(of: &field) { raw in
                    String(cString: raw.baseAddress!.assumingMemoryBound(to: CChar.self))
                }
            }
            let device = string(&entry.f_mntfromname)
            guard device.hasPrefix("/dev/") else { continue }
            table[(device as NSString).lastPathComponent] =
                MountInfo(mountPoint: string(&entry.f_mntonname),
                          fsType: string(&entry.f_fstypename),
                          readOnly: entry.f_flags & UInt32(MNT_RDONLY) != 0)
        }
        return table
    }
}

/*
 * The menu's one request for a GitHub star.
 *
 * Most people who use this never see the repository: the site's Download button
 * and Homebrew both fetch the DMG directly. So the menu shows one quiet line
 * once disks have mounted read/write through this driver on three separate
 * occasions -- by then the user knows whether it works for them. Clicking the
 * link or dismissing the line retires it for good, and so does following the
 * permanent link in Settings › About. There is no reminder and nothing
 * depends on it.
 *
 * Nothing here touches the network. The link opens in the browser, and what
 * is counted stays in the app group's defaults, beside the login-item flag,
 * which the uninstaller removes with the rest.
 */
enum StarLine {
    static let repository = URL(string: "https://github.com/dr-kbadawi/ttntfs")!

    /// Occasions to see before the line appears.
    static let threshold = 3
    /// New mounts this soon after the last occasion counted belong to it: a
    /// dock full of disks, the partitions of one disk mounting one after
    /// another, an eject and remount while sorting something out.
    static let occasionGap: TimeInterval = 60 * 60

    private static let occasionsKey = "starLineOccasions"
    private static let lastOccasionKey = "starLineLastOccasion"
    private static let countedKey = "starLineCountedMounts"
    private static let bootKey = "starLineBootSession"
    private static let retiredKey = "starLineRetired"

    static func isDue(_ store: UserDefaults = SharedSettings.store) -> Bool {
        !store.bool(forKey: retiredKey) && store.integer(forKey: occasionsKey) >= threshold
    }

    static func retire(_ store: UserDefaults = SharedSettings.store) {
        store.set(true, forKey: retiredKey)
    }

    /// One poll of the inventory: count what is new, remember what has been
    /// counted, and say whether the line is due.
    static func poll(_ partitions: [Partition], now: Date = Date(),
                     store: UserDefaults = SharedSettings.store,
                     boot: String = StarLine.bootSession) -> Bool {
        guard !store.bool(forKey: retiredKey),
              store.integer(forKey: occasionsKey) < threshold else { return isDue(store) }

        // What was counted outlives a relaunch, so a volume that stayed
        // mounted is not counted again when the app starts. It does not
        // outlive a restart: attachment IDs are only unique within one boot.
        let sameBoot = store.string(forKey: bootKey) == boot
        let before: Set<String> = sameBoot ? Set(store.stringArray(forKey: countedKey) ?? []) : []
        let step = newMounts(partitions, counted: before)
        if step.counted != before || !sameBoot {
            store.set(step.counted.sorted(), forKey: countedKey)
            store.set(boot, forKey: bootKey)
        }

        guard step.fresh > 0 else { return false }
        if let last = store.object(forKey: lastOccasionKey) as? Date,
           now >= last, now.timeIntervalSince(last) < occasionGap {
            return false                                // part of the last occasion
        }
        store.set(now, forKey: lastOccasionKey)
        store.set(store.integer(forKey: occasionsKey) + 1, forKey: occasionsKey)
        return isDue(store)
    }

    /// Volumes mounted read/write by this driver that `counted` has not seen.
    /// The inventory sees a state every two seconds, not mount events, so:
    ///
    /// - A volume is new when it is first seen mounted read/write by this
    ///   driver. One mounted read-only is new when it becomes writable.
    /// - It is forgotten only once it is unmounted, so mounting it again
    ///   makes it new again; a status that flickers while it stays mounted
    ///   does not.
    ///
    /// `counted` holds the volumes already counted and still mounted, keyed
    /// by name and attachment because BSD names are recycled (see
    /// Partition.attachmentID). Pure, so NTFSTests can drive it.
    static func newMounts(_ partitions: [Partition], counted: Set<String>)
        -> (fresh: Int, counted: Set<String>) {
        func key(_ p: Partition) -> String { "\(p.bsdName)#\(p.attachmentID)" }
        var kept = counted.intersection(partitions.filter(\.isMounted).map(key))
        var fresh = 0
        for p in partitions where p.isMounted && p.servedByOurDriver && !p.mountedReadOnly
                                  && !kept.contains(key(p)) {
            kept.insert(key(p))
            fresh += 1
        }
        return (fresh, kept)
    }

    /// A UUID the kernel makes up at every boot.
    static let bootSession: String = {
        var size = 0
        guard sysctlbyname("kern.bootsessionuuid", nil, &size, nil, 0) == 0, size > 0 else { return "" }
        var buffer = [CChar](repeating: 0, count: size)
        guard sysctlbyname("kern.bootsessionuuid", &buffer, &size, nil, 0) == 0 else { return "" }
        return String(cString: buffer)
    }()
}

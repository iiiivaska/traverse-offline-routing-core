import Foundation
import XCTest
@testable import OfflineRoutingCore

final class OfflineRoutingCoreTests: XCTestCase {
    private var tempDir: URL!

    override func setUpWithError() throws {
        let base = FileManager.default.temporaryDirectory
        tempDir = base.appendingPathComponent("tv-route-swift-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tempDir, withIntermediateDirectories: true)
    }

    override func tearDownWithError() throws {
        if let dir = tempDir {
            try? FileManager.default.removeItem(at: dir)
        }
    }

    private func makeSyntheticTile(seed: UInt32, byteCount: Int) -> Data {
        var bytes = [UInt8](repeating: 0, count: byteCount)
        var x = seed ^ 0x9e37_79b9
        for i in 0..<byteCount {
            x ^= x << 13
            x ^= x >> 17
            x ^= x << 5
            bytes[i] = UInt8(truncatingIfNeeded: x)
        }
        return Data(bytes)
    }

    private func writeUstarTar(at url: URL, entries: [(String, Data)]) throws {
        var archive = Data()
        let zeroBlock = Data(count: 512)

        for (name, payload) in entries {
            var header = [UInt8](repeating: 0, count: 512)
            let nameBytes = Array(name.utf8)
            precondition(nameBytes.count < 100)
            for (i, b) in nameBytes.enumerated() { header[i] = b }

            func writeOctal(_ value: UInt64, offset: Int, width: Int) {
                let formatted = String(format: "%0*llo", width - 1, value)
                let ascii = Array(formatted.utf8)
                for i in 0..<min(ascii.count, width - 1) {
                    header[offset + i] = ascii[i]
                }
                header[offset + width - 1] = 0
            }

            writeOctal(0o644, offset: 100, width: 8)
            writeOctal(0, offset: 108, width: 8)
            writeOctal(0, offset: 116, width: 8)
            writeOctal(UInt64(payload.count), offset: 124, width: 12)
            writeOctal(0, offset: 136, width: 12)
            for i in 148..<156 { header[i] = 0x20 }
            header[156] = UInt8(ascii: "0")
            let magic: [UInt8] = Array("ustar".utf8) + [0, UInt8(ascii: "0"), UInt8(ascii: "0")]
            for (i, b) in magic.enumerated() { header[257 + i] = b }

            let sum = header.reduce(UInt32(0)) { $0 + UInt32($1) }
            let chk = Array(String(format: "%06o", sum).utf8)
            for i in 0..<6 { header[148 + i] = chk[i] }
            header[154] = 0
            header[155] = 0x20

            archive.append(contentsOf: header)
            archive.append(payload)
            let rem = payload.count % 512
            if rem != 0 {
                archive.append(Data(count: 512 - rem))
            }
        }
        archive.append(zeroBlock)
        archive.append(zeroBlock)
        try archive.write(to: url)
    }

    func testABIVersionAndBufferRoundTrip() throws {
        XCTAssertEqual(OfflineRoutingABI.version, 1)
        XCTAssertEqual(OfflineRoutingABI.allocateZeroedByteCount(32), 32)
        XCTAssertNil(OfflineRoutingABI.allocateZeroedByteCount(0))

        let l2North = try OfflineRoutingABI.tileId(lat: 52.51450, lon: 13.35010, level: 2)
        XCTAssertEqual(l2North.tileIndex, 821_573)
        let l2South = try OfflineRoutingABI.tileId(lat: 52.49000, lon: 13.35010, level: 2)
        XCTAssertEqual(l2South.tileIndex, 820_133)
    }

    func testEpochMismatchAndEnospcReserve() throws {
        let l0 = makeSyntheticTile(seed: 1, byteCount: 8192)
        var l0Mutated = l0
        l0Mutated[100] ^= 0xff
        let l2A = makeSyntheticTile(seed: 2, byteCount: 8192)
        let l2B = makeSyntheticTile(seed: 3, byteCount: 8192)

        let packA = tempDir.appendingPathComponent("pack_a.tar")
        let packB = tempDir.appendingPathComponent("pack_b.tar")
        let packBMut = tempDir.appendingPathComponent("pack_b_mut.tar")
        let activeDir = tempDir.appendingPathComponent("active")

        try writeUstarTar(at: packA, entries: [("0/003/198.gph", l0), ("2/000/820/133.gph", l2A)])
        try writeUstarTar(at: packB, entries: [("0/003/198.gph", l0), ("2/000/821/573.gph", l2B)])
        try writeUstarTar(at: packBMut, entries: [("0/003/198.gph", l0Mutated), ("2/000/821/573.gph", l2B)])

        let v1 = try MultiPackAssembler.assemble(
            packs: [PackInput(tarPath: packA.path, graphEpochId: "epoch-1")],
            outputDir: activeDir.path
        )
        XCTAssertEqual(try MultiPackAssembler.readActiveVersion(outputDir: activeDir.path), v1.activeFilename)

        XCTAssertThrowsError(try MultiPackAssembler.assemble(
            packs: [
                PackInput(tarPath: packA.path, graphEpochId: "epoch-1"),
                PackInput(tarPath: packB.path, graphEpochId: "epoch-2"),
            ],
            outputDir: activeDir.path
        )) { error in
            XCTAssertEqual(error as? OfflineRoutingError, .epochMismatch)
        }

        XCTAssertThrowsError(try MultiPackAssembler.assemble(
            packs: [
                PackInput(tarPath: packA.path, graphEpochId: "epoch-1"),
                PackInput(tarPath: packBMut.path, graphEpochId: "epoch-1"),
            ],
            outputDir: activeDir.path
        )) { error in
            XCTAssertEqual(error as? OfflineRoutingError, .epochMismatch)
        }

        XCTAssertThrowsError(try MultiPackAssembler.assemble(
            packs: [
                PackInput(tarPath: packA.path, graphEpochId: "epoch-1"),
                PackInput(tarPath: packB.path, graphEpochId: "epoch-1"),
            ],
            outputDir: activeDir.path,
            overrideFreeBytes: OfflineRoutingABI.defaultWalReserveBytes
        )) { error in
            XCTAssertEqual(error as? OfflineRoutingError, .noSpace)
        }

        XCTAssertEqual(try MultiPackAssembler.readActiveVersion(outputDir: activeDir.path), v1.activeFilename)
    }

    func testStripEmbeddedIndexCrossBorderAndUnlinkZeroSigbus() throws {
        let l0 = makeSyntheticTile(seed: 10, byteCount: 32_768)
        let l1 = makeSyntheticTile(seed: 11, byteCount: 32_768)
        let l2A = makeSyntheticTile(seed: 12, byteCount: 32_768)
        let l2B = makeSyntheticTile(seed: 13, byteCount: 32_768)

        let packA = tempDir.appendingPathComponent("pack_a_indexed.tar")
        let packB = tempDir.appendingPathComponent("pack_b.tar")
        let activeDir = tempDir.appendingPathComponent("active")

        try writeUstarTar(at: packA, entries: [
            ("index.bin", Data(repeating: 0x55, count: 48)),
            ("0/003/198.gph", l0),
            ("1/051/313.gph", l1),
            ("2/000/820/133.gph", l2A),
        ])
        try writeUstarTar(at: packB, entries: [
            ("0/003/198.gph", l0),
            ("1/051/313.gph", l1),
            ("2/000/821/573.gph", l2B),
        ])

        // 1. Assemble Pack A (v1) and open Actor v1
        let v1 = try MultiPackAssembler.assemble(
            packs: [PackInput(tarPath: packA.path, graphEpochId: "epoch-berlin")],
            outputDir: activeDir.path
        )
        XCTAssertEqual(v1.tileCount, 3)

        let actorV1 = try RouterActor(tilesTarPath: v1.combinedTarPath)
        defer { actorV1.close() }
        XCTAssertGreaterThanOrEqual(try actorV1.workerStackSizeBytes, OfflineRoutingABI.actorStackSizeBytes)

        // Probing Pack B on Pack A only -> error 171 (zero L0/L1 leakage)
        XCTAssertThrowsError(try actorV1.locate(lat: 52.51450, lon: 13.35010)) { error in
            XCTAssertEqual(error as? OfflineRoutingError, .noSuitableEdges)
        }

        // 2. Assemble Pack A + Pack B (v2), unlink v1 while Actor v1 stays pinned!
        let v2 = try MultiPackAssembler.assemble(
            packs: [
                PackInput(tarPath: packA.path, graphEpochId: "epoch-berlin"),
                PackInput(tarPath: packB.path, graphEpochId: "epoch-berlin"),
            ],
            outputDir: activeDir.path
        )
        XCTAssertEqual(v2.tileCount, 4)
        XCTAssertEqual(v2.dedupSharedTiles, 2)
        try FileManager.default.removeItem(atPath: v1.combinedTarPath)

        let actorV2 = try RouterActor(tilesTarPath: v2.combinedTarPath)
        defer { actorV2.close() }
        XCTAssertEqual(try actorV2.tileCount, 4)

        // 3. Interleaved requests on BOTH pinned Actor v1 (after unlink!) and Actor v2 -> 0 SIGBUS
        let crossReq = RouteRequest(waypoints: [
            RouteCoordinate(lat: 52.49000, lon: 13.35010),
            RouteCoordinate(lat: 52.51450, lon: 13.35010),
        ])
        let intraAReq = RouteRequest(waypoints: [
            RouteCoordinate(lat: 52.48500, lon: 13.34500),
            RouteCoordinate(lat: 52.49500, lon: 13.35500),
        ])

        for _ in 0..<10 {
            let v1Resp = try actorV1.route(intraAReq)
            XCTAssertGreaterThan(v1Resp.distanceMeters, 500)
            XCTAssertThrowsError(try actorV1.route(crossReq)) { error in
                XCTAssertEqual(error as? OfflineRoutingError, .noSuitableEdges)
            }

            let v2Resp = try actorV2.route(crossReq)
            XCTAssertGreaterThan(v2Resp.distanceMeters, 2500)
            XCTAssertEqual(v2Resp.tilesTraversed, 4)
            XCTAssertFalse(v2Resp.polyline6.isEmpty)
        }

        let trace = try actorV2.traceAttributes(shape: crossReq.waypoints)
        XCTAssertEqual(trace.tilesTouched, 2)
        XCTAssertEqual(trace.matchedPointCount, 2)
    }
}

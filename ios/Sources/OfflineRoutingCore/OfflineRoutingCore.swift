import COfflineRoutingCore
import Foundation

public enum OfflineRoutingError: Error, Equatable, Sendable {
    case invalidArgument
    case outOfMemory
    case ioError
    case noPath
    case epochMismatch
    case noSpace
    case corruptArchive
    case notFound
    case noSuitableEdges // Canonical Valhalla error 171
    case internalError(Int32)

    static func from(_ status: tv_route_status_t) -> OfflineRoutingError {
        switch status {
        case TV_ROUTE_ERR_INVALID_ARG:
            return .invalidArgument
        case TV_ROUTE_ERR_OUT_OF_MEMORY:
            return .outOfMemory
        case TV_ROUTE_ERR_IO:
            return .ioError
        case TV_ROUTE_ERR_NO_PATH:
            return .noPath
        case TV_ROUTE_ERR_EPOCH_MISMATCH:
            return .epochMismatch
        case TV_ROUTE_ERR_NO_SPACE:
            return .noSpace
        case TV_ROUTE_ERR_CORRUPT_ARCHIVE:
            return .corruptArchive
        case TV_ROUTE_ERR_NOT_FOUND:
            return .notFound
        case TV_ROUTE_ERR_NO_SUITABLE_EDGES:
            return .noSuitableEdges
        default:
            return .internalError(Int32(status.rawValue))
        }
    }
}

public enum OfflineRoutingABI {
    public static var version: UInt32 {
        tv_route_abi_version()
    }

    public static var defaultWalReserveBytes: UInt64 {
        UInt64(TV_ROUTE_DEFAULT_WAL_RESERVE_BYTES)
    }

    public static var defaultSearchCutoffMeters: Double {
        TV_ROUTE_DEFAULT_SEARCH_CUTOFF_M
    }

    public static var defaultStepsFactor: Double {
        TV_ROUTE_DEFAULT_STEPS_FACTOR
    }

    public static var actorStackSizeBytes: Int {
        Int(TV_ROUTE_ACTOR_STACK_SIZE_BYTES)
    }

    public static func allocateZeroedByteCount(_ count: Int) -> Int? {
        guard count > 0 else { return nil }
        var buf = tv_route_buffer_t(data: nil, len: 0)
        let status = tv_route_buffer_alloc(count, &buf)
        guard status == TV_ROUTE_OK else { return nil }
        defer { tv_route_buffer_free(&buf) }
        return buf.len
    }

    public static func tileId(
        lat: Double,
        lon: Double,
        level: UInt8
    ) throws -> (tileIndex: UInt32, packedGraphId: UInt32) {
        var idx: UInt32 = 0
        var packed: UInt32 = 0
        let status = tv_route_tile_id_for_lat_lon(lat, lon, level, &idx, &packed)
        guard status == TV_ROUTE_OK else {
            throw OfflineRoutingError.from(status)
        }
        return (idx, packed)
    }
}

public struct PackInput: Equatable, Sendable {
    public let tarPath: String
    public let graphEpochId: String

    public init(tarPath: String, graphEpochId: String) {
        self.tarPath = tarPath
        self.graphEpochId = graphEpochId
    }
}

public struct AssemblyResult: Equatable, Sendable {
    public let combinedTarPath: String
    public let activeFilename: String
    public let versionTag: String
    public let tileCount: UInt32
    public let dedupSharedTiles: UInt32
    public let l0TileCount: UInt32
    public let l1TileCount: UInt32
    public let l2TileCount: UInt32
    public let tarBytes: UInt64
}

public struct RouteCoordinate: Equatable, Sendable {
    public let lat: Double
    public let lon: Double

    public init(lat: Double, lon: Double) {
        self.lat = lat
        self.lon = lon
    }
}

public struct RouteRequest: Equatable, Sendable {
    public let waypoints: [RouteCoordinate]
    public let searchCutoffMeters: Double
    public let stepsFactor: Double

    public init(
        waypoints: [RouteCoordinate],
        searchCutoffMeters: Double = TV_ROUTE_DEFAULT_SEARCH_CUTOFF_M,
        stepsFactor: Double = TV_ROUTE_DEFAULT_STEPS_FACTOR
    ) {
        self.waypoints = waypoints
        self.searchCutoffMeters = searchCutoffMeters
        self.stepsFactor = stepsFactor
    }
}

public struct RouteResponse: Equatable, Sendable {
    public let distanceMeters: Double
    public let durationSeconds: Double
    public let maxSnapDistanceMeters: Double
    public let tilesTraversed: UInt32
    public let geometry: [RouteCoordinate]
    public let polyline6: String
}

public struct LocateResult: Equatable, Sendable {
    public let snapped: RouteCoordinate
    public let snapDistanceMeters: Double
    public let packedTileId: UInt32
    public let tileLevel: UInt8
    public let tileIndex: UInt32
    public let tileByteSize: UInt32
}

public struct TraceResult: Equatable, Sendable {
    public let matchedDistanceMeters: Double
    public let matchedPointCount: UInt32
    public let tilesTouched: UInt32
    public let tileIds: [UInt32]
}

private func cStringFromTuple<T>(_ tuple: T) -> String {
    withUnsafeBytes(of: tuple) { rawBuf in
        let bytes = rawBuf.bindMemory(to: CChar.self)
        return String(cString: bytes.baseAddress!)
    }
}

public enum MultiPackAssembler {
    public static func assemble(
        packs: [PackInput],
        outputDir: String,
        walReserveBytes: UInt64 = 0,
        overrideFreeBytes: UInt64 = 0
    ) throws -> AssemblyResult {
        guard !packs.isEmpty else {
            throw OfflineRoutingError.invalidArgument
        }

        let tarCStrs = packs.map { strdup($0.tarPath) }
        let epochCStrs = packs.map { strdup($0.graphEpochId) }
        defer {
            for ptr in tarCStrs { free(ptr) }
            for ptr in epochCStrs { free(ptr) }
        }

        let cInputs: [tv_route_pack_input_t] = zip(tarCStrs, epochCStrs).map { tarPtr, epochPtr in
            tv_route_pack_input_t(tar_path: tarPtr, graph_epoch_id: epochPtr)
        }

        var cResult = tv_route_assembly_result_t()
        let status: tv_route_status_t = cInputs.withUnsafeBufferPointer { buf in
            outputDir.withCString { dirPtr in
                tv_route_assemble_packs(
                    buf.baseAddress,
                    buf.count,
                    dirPtr,
                    walReserveBytes,
                    overrideFreeBytes,
                    &cResult
                )
            }
        }
        guard status == TV_ROUTE_OK else {
            throw OfflineRoutingError.from(status)
        }

        return AssemblyResult(
            combinedTarPath: cStringFromTuple(cResult.combined_tar_path),
            activeFilename: cStringFromTuple(cResult.active_filename),
            versionTag: cStringFromTuple(cResult.version_tag),
            tileCount: cResult.tile_count,
            dedupSharedTiles: cResult.dedup_shared_tiles,
            l0TileCount: cResult.l0_tile_count,
            l1TileCount: cResult.l1_tile_count,
            l2TileCount: cResult.l2_tile_count,
            tarBytes: cResult.tar_bytes
        )
    }

    public static func readActiveVersion(outputDir: String) throws -> String {
        var buffer = [CChar](repeating: 0, count: 128)
        var outLen: Int = 0
        let status: tv_route_status_t = outputDir.withCString { dirPtr in
            buffer.withUnsafeMutableBufferPointer { buf in
                tv_route_read_active_version(dirPtr, buf.baseAddress, buf.count, &outLen)
            }
        }
        guard status == TV_ROUTE_OK else {
            throw OfflineRoutingError.from(status)
        }
        return String(cString: buffer)
    }
}

public final class RouterActor: @unchecked Sendable {
    private let lock = NSLock()
    private var handle: OpaquePointer?

    public init(tilesTarPath: String) throws {
        var rawActor: OpaquePointer?
        let status = tilesTarPath.withCString { pathPtr in
            tv_route_actor_open(pathPtr, &rawActor)
        }
        guard status == TV_ROUTE_OK, let opened = rawActor else {
            throw OfflineRoutingError.from(status)
        }
        self.handle = opened
    }

    deinit {
        close()
    }

    public func close() {
        lock.lock()
        let actor = handle
        handle = nil
        lock.unlock()
        if let actor {
            tv_route_actor_close(actor)
        }
    }

    public var tileCount: UInt32 {
        get throws {
            try withActor { actor in
                var count: UInt32 = 0
                let status = tv_route_actor_tile_count(actor, &count)
                guard status == TV_ROUTE_OK else {
                    throw OfflineRoutingError.from(status)
                }
                return count
            }
        }
    }

    public var workerStackSizeBytes: Int {
        get throws {
            try withActor { actor in
                var stackSize: Int = 0
                let status = tv_route_actor_worker_stack_size(actor, &stackSize)
                guard status == TV_ROUTE_OK else {
                    throw OfflineRoutingError.from(status)
                }
                return stackSize
            }
        }
    }

    public func locate(
        lat: Double,
        lon: Double,
        searchCutoffMeters: Double = TV_ROUTE_DEFAULT_SEARCH_CUTOFF_M
    ) throws -> LocateResult {
        try withActor { actor in
            var cLoc = tv_route_locate_result_t()
            let status = tv_route_actor_locate(actor, lat, lon, searchCutoffMeters, &cLoc)
            guard status == TV_ROUTE_OK else {
                throw OfflineRoutingError.from(status)
            }
            return LocateResult(
                snapped: RouteCoordinate(lat: cLoc.snapped.lat, lon: cLoc.snapped.lon),
                snapDistanceMeters: cLoc.snap_distance_m,
                packedTileId: cLoc.packed_tile_id,
                tileLevel: cLoc.tile_level,
                tileIndex: cLoc.tile_index,
                tileByteSize: cLoc.tile_byte_size
            )
        }
    }

    public func route(_ request: RouteRequest) throws -> RouteResponse {
        try withActor { actor in
            let cCoords = request.waypoints.map { tv_route_coord_t(lat: $0.lat, lon: $0.lon) }
            var cResp = tv_route_response_t()
            defer { tv_route_response_free(&cResp) }

            let status: tv_route_status_t = cCoords.withUnsafeBufferPointer { buf in
                var cReq = tv_route_request_t(
                    waypoints: buf.baseAddress,
                    waypoint_count: buf.count,
                    costing: TV_ROUTE_COSTING_BICYCLE,
                    search_cutoff_m: request.searchCutoffMeters,
                    steps_factor: request.stepsFactor
                )
                return tv_route_actor_route(actor, &cReq, &cResp)
            }
            guard status == TV_ROUTE_OK else {
                throw OfflineRoutingError.from(status)
            }

            var points: [RouteCoordinate] = []
            if let base = cResp.geometry_points, cResp.point_count > 0 {
                let count = Int(cResp.point_count)
                points.reserveCapacity(count)
                for i in 0..<count {
                    points.append(RouteCoordinate(lat: base[i].lat, lon: base[i].lon))
                }
            }
            let poly = cResp.polyline6.map { String(cString: $0) } ?? ""
            return RouteResponse(
                distanceMeters: cResp.distance_m,
                durationSeconds: cResp.duration_s,
                maxSnapDistanceMeters: cResp.max_snap_distance_m,
                tilesTraversed: cResp.tiles_traversed,
                geometry: points,
                polyline6: poly
            )
        }
    }

    public func traceAttributes(
        shape: [RouteCoordinate],
        searchCutoffMeters: Double = TV_ROUTE_DEFAULT_SEARCH_CUTOFF_M
    ) throws -> TraceResult {
        try withActor { actor in
            let cCoords = shape.map { tv_route_coord_t(lat: $0.lat, lon: $0.lon) }
            var cRes = tv_route_trace_result_t()
            defer { tv_route_trace_result_free(&cRes) }

            let status: tv_route_status_t = cCoords.withUnsafeBufferPointer { buf in
                var cReq = tv_route_trace_request_t(
                    shape: buf.baseAddress,
                    shape_count: buf.count,
                    search_cutoff_m: searchCutoffMeters
                )
                return tv_route_actor_trace_attributes(actor, &cReq, &cRes)
            }
            guard status == TV_ROUTE_OK else {
                throw OfflineRoutingError.from(status)
            }

            var tileIds: [UInt32] = []
            if let base = cRes.tile_ids, cRes.tiles_touched > 0 {
                let count = Int(cRes.tiles_touched)
                tileIds.reserveCapacity(count)
                for i in 0..<count {
                    tileIds.append(base[i])
                }
            }
            return TraceResult(
                matchedDistanceMeters: cRes.matched_distance_m,
                matchedPointCount: cRes.matched_point_count,
                tilesTouched: cRes.tiles_touched,
                tileIds: tileIds
            )
        }
    }

    private func withActor<T>(_ body: (OpaquePointer) throws -> T) throws -> T {
        lock.lock()
        defer { lock.unlock() }
        guard let actor = handle else {
            throw OfflineRoutingError.invalidArgument
        }
        return try body(actor)
    }
}

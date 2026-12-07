// swift-tools-version: 5.9
import PackageDescription

// Autonomous Layer-0 source package for host/iOS Walking Skeleton verification.
// On SemVer binary releases linking full Valhalla (ADR-005 §4.3), the release pipeline
// commits a .binaryTarget pointing to TraVerseOfflineRoutingCore.xcframework.zip + SHA-256.
let package = Package(
    name: "TraVerseOfflineRoutingCore",
    platforms: [
        .iOS(.v16),
        .macOS(.v13),
    ],
    products: [
        .library(
            name: "OfflineRoutingCore",
            targets: ["OfflineRoutingCore"]
        ),
    ],
    targets: [
        .target(
            name: "COfflineRoutingCore",
            path: ".",
            exclude: [
                "ios",
                "android",
                "examples",
                "exports",
                "fixtures",
                "tests",
                ".github",
                "CMakeLists.txt",
                "settings.gradle.kts",
                "build.gradle.kts",
                "publish-manifest.json",
                "README.md",
                "API.md",
                "CHANGELOG.md",
                "LICENSE",
                "THIRD_PARTY_NOTICES.md",
            ],
            sources: [
                "src/route_core.cpp",
                "src/route_log.cpp",
                "src/multipack_assembler.cpp",
                "src/router_actor.cpp",
                "src/valhalla_json.cpp",
            ],
            publicHeadersPath: "include",
            cxxSettings: [
                .headerSearchPath("include"),
                .headerSearchPath("src"),
                .define("TV_ROUTE_WITH_VALHALLA", to: "0"),
            ],
            linkerSettings: [
                .linkedLibrary("pthread", .when(platforms: [.linux])),
            ]
        ),
        .target(
            name: "OfflineRoutingCore",
            dependencies: ["COfflineRoutingCore"],
            path: "ios/Sources/OfflineRoutingCore"
        ),
        .testTarget(
            name: "OfflineRoutingCoreTests",
            dependencies: ["OfflineRoutingCore"],
            path: "ios/Tests/OfflineRoutingCoreTests"
        ),
    ],
    cxxLanguageStandard: .cxx20
)

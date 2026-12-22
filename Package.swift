// swift-tools-version: 6.2

import PackageDescription

let package = Package(
    name: "SwiptermKit",
    platforms: [.iOS(.v15), .macOS(.v14)],
    products: [
        .library(name: "SwiptermKit", targets: ["SwiptermKit"]),
        .library(name: "SwiptermRuntime", type: .dynamic, targets: ["SwiptermKit", "SwiptermKernel"]),
        .library(name: "SwiptermKernel", targets: ["SwiptermKernel"]),
        .library(name: "SwiptermDarwin", targets: ["SwiptermDarwin"]),
    ],
    targets: [
        .binaryTarget(
            name: "LibSwipterm",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.db321e11ff41/LibSwipterm.xcframework.zip",
            checksum: "9772ec59a4e6e01d5fc8104579d5abfceb38c9053ffb7a513fdfe85b00afa487"
        ),
        .binaryTarget(
            name: "LibSwiptermKernel",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.db321e11ff41/LibSwiptermKernel.xcframework.zip",
            checksum: "3979e10cb7ec246a521fa2e2d349f9629bb134a3ee2bee0a22a4196e3cdac474"
        ),
        .binaryTarget(
            name: "LibSwiptermDarwin",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.db321e11ff41/LibSwiptermDarwin.xcframework.zip",
            checksum: "f87f6390d5b1ac8bb01065d5d0430d0d35d90575ff1ccccbaaa3b32889b57ccd"
        ),
        .target(
            name: "CSwiptermKit",
            dependencies: ["LibSwipterm"],
            path: "VMM/include/CSwiptermKit",
            publicHeadersPath: ".",
            linkerSettings: [
                .linkedLibrary("archive"),
                .linkedLibrary("z"),
            ]
        ),
        .target(name: "SwiptermSupport"),
        .target(
            name: "SwiptermKit",
            dependencies: ["CSwiptermKit", "LibSwipterm", "SwiptermSupport"],
            linkerSettings: [
                .linkedFramework("IOKit"),
            ]
        ),
        .target(
            name: "SwiptermKernel",
            dependencies: ["SwiptermKit", "LibSwiptermKernel"]
        ),
        .target(
            name: "SwiptermDarwin",
            dependencies: ["LibSwiptermDarwin", "SwiptermSupport"],
            linkerSettings: [
                .linkedFramework("CoreFoundation"),
                .linkedLibrary("archive"),
            ]
        ),
    ]
)

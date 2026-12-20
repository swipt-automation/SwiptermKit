// swift-tools-version: 6.2

import PackageDescription

let package = Package(
    name: "SwiptermKit",
    platforms: [.iOS(.v15), .macOS(.v14)],
    products: [
        .library(name: "SwiptermKit", targets: ["SwiptermKit"]),
        .library(name: "SwiptermRuntime", type: .dynamic, targets: ["SwiptermKit", "SwiptermKernel"]),
        .library(name: "SwiptermKernel", targets: ["SwiptermKernel"]),
    ],
    targets: [
        .binaryTarget(
            name: "LibSwipterm",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.8f592a726e98/LibSwipterm.xcframework.zip",
            checksum: "d93f508b903c2c9b3562729c75729bb29f88027ad13cc84ad1dc83bd71b445df"
        ),
        .binaryTarget(
            name: "LibSwiptermKernel",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.8f592a726e98/LibSwiptermKernel.xcframework.zip",
            checksum: "745bec3d9cf574ea98e682a2e8a7ee3749d76fae5acfeea4bba6c0f23d6a891e"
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
        .target(
            name: "SwiptermKit",
            dependencies: ["CSwiptermKit", "LibSwipterm"],
            linkerSettings: [
                .linkedFramework("IOKit"),
            ]
        ),
        .target(
            name: "SwiptermKernel",
            dependencies: ["SwiptermKit", "LibSwiptermKernel"]
        ),
    ]
)

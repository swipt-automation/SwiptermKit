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
            name: "CLibSwipterm",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.bdf5bc934c0d/CLibSwipterm.xcframework.zip",
            checksum: "ad899d027483075e25a3226d3dad9f5764ba37d94f4852916e98680fc2c5bb9b"
        ),
        .binaryTarget(
            name: "LibSwiptermKernel",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.bdf5bc934c0d/LibSwiptermKernel.xcframework.zip",
            checksum: "a32bfa5502c6faa4f0a742e5b4082d44f9b499ebd23e8a8fea422843735311a5"
        ),
        .binaryTarget(
            name: "LibSwiptermDarwin",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.bdf5bc934c0d/LibSwiptermDarwin.xcframework.zip",
            checksum: "58a225a2ed8134c1a6274c54b9d416192c67ffdc6f1cb4e63534869859e5f0a1"
        ),
        .target(
            name: "LibSwipterm",
            dependencies: ["CLibSwipterm"],
            path: "Frameworks/Sources/LibSwipterm"
        ),
        .target(
            name: "CSwiptermKit",
            dependencies: ["CLibSwipterm"],
            path: "VMM/include/CSwiptermKit",
            publicHeadersPath: "."
        ),
        .target(name: "SwiptermSupport"),
        .target(
            name: "SwiptermKit",
            dependencies: ["CSwiptermKit", "LibSwipterm", "SwiptermSupport"]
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

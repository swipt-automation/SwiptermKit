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
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.2a0c67af7e52/LibSwipterm.xcframework.zip",
            checksum: "1c744a90d414a09325789f382af07bd33f1fc395e68ecc505bacc108fa43d74d"
        ),
        .binaryTarget(
            name: "LibSwiptermKernel",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.2a0c67af7e52/LibSwiptermKernel.xcframework.zip",
            checksum: "d6b577b4a6e7a81b08f7b0e0d99cfcfa811926d2d275d897246ac4b6ebe7a1d4"
        ),
        .binaryTarget(
            name: "LibSwiptermDarwin",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.2a0c67af7e52/LibSwiptermDarwin.xcframework.zip",
            checksum: "e3856d8fdce1dd564078e4fed1048f2f76d498e73287d809e41be056c576ae82"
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
                .linkedFramework("Foundation"),
                .linkedFramework("Security"),
                .linkedLibrary("AppleArchive"),
                .linkedLibrary("archive"),
            ]
        ),
    ]
)

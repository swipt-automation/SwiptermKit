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
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.bcafa6006b36/CLibSwipterm.xcframework.zip",
            checksum: "868e0b5d490654c06c3de6fae4f907586e6525f8ed5c73223be2298374da34d8"
        ),
        .binaryTarget(
            name: "LibSwiptermKernel",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.bcafa6006b36/LibSwiptermKernel.xcframework.zip",
            checksum: "6abddca5f57ea570e1b8541cb56e29c4f4ea13f7f065a0c9f7320283def168a2"
        ),
        .binaryTarget(
            name: "LibSwiptermDarwin",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.bcafa6006b36/LibSwiptermDarwin.xcframework.zip",
            checksum: "23f2bb6008d5a3028eeeedac925afd7e3b22ffc45329b80b866cccf29fa874a0"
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

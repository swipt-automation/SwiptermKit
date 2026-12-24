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
    dependencies: [
        .package(url: "https://github.com/swipt-automation/swipterm-darwin-system", exact: "0.1.2026122401"),
    ],
    targets: [
        .binaryTarget(
            name: "CLibSwipterm",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.13fb01175a95/CLibSwipterm.xcframework.zip",
            checksum: "e37c96020d92c8a70d322ec44a6425c820e721e4f084be06bf170c401bc3a91d"
        ),
        .binaryTarget(
            name: "LibSwiptermKernel",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.13fb01175a95/LibSwiptermKernel.xcframework.zip",
            checksum: "e79a6e24b6fd6c4b35c70d2e721c1b8ad0bbacf2b818b2921e8e99b2d71524f2"
        ),
        .binaryTarget(
            name: "LibSwiptermDarwin",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.13fb01175a95/LibSwiptermDarwin.xcframework.zip",
            checksum: "ccebd94e6900f6cde4df215016447c69b75fe6e307b74425f8805622fe14bd72"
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
            dependencies: [
                "LibSwiptermDarwin",
                "SwiptermSupport",
                .product(name: "SwiptermDarwinSystem", package: "swipterm-darwin-system"),
            ],
            linkerSettings: [
                .linkedFramework("CoreFoundation"),
                .linkedLibrary("archive"),
            ]
        ),
    ]
)

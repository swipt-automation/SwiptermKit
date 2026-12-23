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
        .package(url: "https://github.com/swipt-automation/swipterm-darwin-system", exact: "0.1.2026122301"),
    ],
    targets: [
        .binaryTarget(
            name: "CLibSwipterm",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.4ee684837953/CLibSwipterm.xcframework.zip",
            checksum: "ad899d027483075e25a3226d3dad9f5764ba37d94f4852916e98680fc2c5bb9b"
        ),
        .binaryTarget(
            name: "LibSwiptermKernel",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.4ee684837953/LibSwiptermKernel.xcframework.zip",
            checksum: "5753f113dcb6cec7da1f2d21b07c94f87c0676a0cda451fdea6a4eb1e6020278"
        ),
        .binaryTarget(
            name: "LibSwiptermDarwin",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.4ee684837953/LibSwiptermDarwin.xcframework.zip",
            checksum: "606270e3ca412fd8372821772b8956c108b39844e7da9a17aff37d54eab8bd26"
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

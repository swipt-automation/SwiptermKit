// swift-tools-version: 6.2

import PackageDescription

let package = Package(
    name: "SwiptermKit",
    platforms: [.iOS(.v15), .macOS(.v14)],
    products: [
        .library(name: "SwiptermKit", targets: ["SwiptermKit"]),
        .library(name: "SwiptermKernel", targets: ["SwiptermKernel"]),
        .library(name: "SwiptermDarwin", targets: ["SwiptermDarwin"]),
    ],
    targets: [
        .binaryTarget(
            name: "LibSwipterm",
            path: "Frameworks/LibSwipterm.xcframework"
        ),
        .binaryTarget(
            name: "LibSwiptermKernel",
            path: "Frameworks/LibSwiptermKernel.xcframework"
        ),
        .binaryTarget(
            name: "LibSwiptermDarwin",
            path: "Frameworks/LibSwiptermDarwin.xcframework"
        ),
        .target(
            name: "CSwiptermKit",
            dependencies: ["LibSwipterm"],
            path: "VMM/include/CSwiptermKit",
            publicHeadersPath: ".",
            linkerSettings: [
                .linkedLibrary("archive"),
                .linkedLibrary("z"),
                .linkedFramework("CoreFoundation"),
            ]
        ),
        .target(
            name: "SwiptermKit",
            dependencies: ["CSwiptermKit", "LibSwipterm"]
        ),
        .target(
            name: "SwiptermKernel",
            dependencies: ["SwiptermKit", "LibSwiptermKernel"]
        ),
        .target(
            name: "SwiptermDarwin",
            dependencies: ["SwiptermKit", "LibSwiptermDarwin"],
            linkerSettings: [
                .linkedFramework("Foundation"),
                .linkedFramework("CoreGraphics"),
                .linkedFramework("ImageIO"),
                .linkedLibrary("objc"),
                .linkedLibrary("c++"),
                .linkedLibrary("xml2", .when(platforms: [.iOS])),
            ]
        ),
    ]
)

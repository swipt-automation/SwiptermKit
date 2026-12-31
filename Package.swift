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
        // For the app extension that runs the processes of containers. Frameworks/libdarwin_runner.dylib of the
        // extension is a copy of the one in the framework.
        .library(name: "SwiptermDarwinWorker", targets: ["LibSwiptermDarwinWorker"]),
    ],
    dependencies: [
        .package(url: "https://github.com/swipt-automation/swipterm-darwin-system", exact: "0.1.2026123001"),
    ],
    targets: [
        .binaryTarget(
            name: "CLibSwipterm",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.81367b296ed9/CLibSwipterm.xcframework.zip",
            checksum: "db269660d119c9ca902d5d4ba59f9f7d15018f5c01e60fa28b472775668177f5"
        ),
        .binaryTarget(
            name: "LibSwiptermKernel",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.81367b296ed9/LibSwiptermKernel.xcframework.zip",
            checksum: "dfd8607f5dacc7ed60c2534ef73386eb3290486e387aaccd4841cca106c9e352"
        ),
        .binaryTarget(
            name: "LibSwiptermDarwin",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.81367b296ed9/LibSwiptermDarwin.xcframework.zip",
            checksum: "799ed3bd00f30125cbb6a92d0bd8b885afa902019a3b4b401e19051e9ad5def7"
        ),
        .binaryTarget(
            name: "LibSwiptermDarwinWorker",
            url: "https://github.com/swipt-automation/SwiptermKit/releases/download/binary.81367b296ed9/LibSwiptermDarwinWorker.xcframework.zip",
            checksum: "af13effac643375abfabc620287a6d631c46a1817a83e972837ea9dda99aa878"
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
                .linkedFramework("Security"),
                .linkedLibrary("archive"),
            ]
        ),
    ]
)

// swift-tools-version: 5.9
import PackageDescription
import Foundation

let package = Package(
    name: "Dice",
    targets: [
        .executableTarget(
            name: "Dice",
            path: ".",
            exclude: ["cfabric.toml", "cfpkg.lock", "target", "features"].filter {
                FileManager.default.fileExists(atPath: $0)
            },
            sources: ["dice.swift"],
            linkerSettings: [.linkedFramework("Security")]
        )
    ]
)

import Foundation
import SwiptermDarwinSystem

public extension DarwinSystem {
    /// The system in the app's bundle, unlike ``root`` nil when there is none.
    static var rootURL: URL? {
        // Accessing the bundle of the package itself ends the process when it is missing.
        let name = "SwiptermDarwinSystem_SwiptermDarwinSystem.bundle"
        for directory in [Bundle.main.resourceURL, Bundle(for: DarwinRuntime.self).resourceURL, Bundle.main.bundleURL] {
            if let bundle = directory.flatMap({ Bundle(url: $0.appendingPathComponent(name)) }) {
                return bundle.url(forResource: "darwin-system", withExtension: nil)
            }
        }
        return nil
    }
}

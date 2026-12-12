import Foundation

// The release feed is shared with Android. Only a canonical macOS tag with the
// exact distribution asset is eligible; URLs from the response are never used.
enum ReleaseCheck {
    private static let repository = "notquite28/gravity-rush-recomp"
    private static let tagPrefix = "macos-v"
    private static let assetName = "gravity-rush-macos-arm64.dmg"

    struct Version: Comparable, CustomStringConvertible, Sendable {
        private let major: Int
        private let minor: Int
        private let patch: Int

        init?(_ value: some StringProtocol) {
            let parts = value.split(separator: ".", omittingEmptySubsequences: false)
            guard parts.count == 3,
                  parts.allSatisfy({ part in
                      !part.isEmpty && part.utf8.allSatisfy { (48...57).contains($0) }
                          && (part.count == 1 || part.first != "0")
                  }),
                  let major = Int(parts[0]), let minor = Int(parts[1]), let patch = Int(parts[2])
            else { return nil }
            self.major = major
            self.minor = minor
            self.patch = patch
        }

        var description: String { "\(major).\(minor).\(patch)" }

        var releaseURL: URL {
            URL(string: "https://github.com/\(repository)/releases/tag/\(tagPrefix)\(self)")!
        }

        static func < (lhs: Version, rhs: Version) -> Bool {
            (lhs.major, lhs.minor, lhs.patch) < (rhs.major, rhs.minor, rhs.patch)
        }
    }

    private struct Release: Decodable {
        struct Asset: Decodable { let name: String }

        let tag_name: String
        let draft: Bool
        let prerelease: Bool
        let assets: [Asset]
    }

    static func newest(in data: Data, newerThan installed: Version) throws -> Version? {
        let releases = try JSONDecoder().decode([Release].self, from: data)
        var best = installed
        for release in releases {
            guard !release.draft, !release.prerelease, release.tag_name.hasPrefix(tagPrefix),
                  let version = Version(release.tag_name.dropFirst(tagPrefix.count)), version > best,
                  release.assets.contains(where: { $0.name == assetName })
            else { continue }
            best = version
        }
        return best > installed ? best : nil
    }

    enum CheckError: LocalizedError {
        case invalidInstalledVersion, invalidResponse, pageTooLarge, morePages

        var errorDescription: String? {
            switch self {
            case .invalidInstalledVersion: "This app has an invalid version number."
            case .invalidResponse: "GitHub did not return a release list."
            case .pageTooLarge: "The GitHub release list is too large."
            case .morePages: "Could not check every page of GitHub releases."
            }
        }
    }

    static func check(installedVersion: String) async throws -> Version? {
        guard let installed = Version(installedVersion) else { throw CheckError.invalidInstalledVersion }
        let maximumPages = 4
        let maximumPageBytes = 2 * 1024 * 1024
        let configuration = URLSessionConfiguration.ephemeral
        configuration.timeoutIntervalForRequest = 5
        configuration.timeoutIntervalForResource = 6
        configuration.httpShouldSetCookies = false
        configuration.urlCredentialStorage = nil
        configuration.urlCache = nil
        let session = URLSession(configuration: configuration)
        defer { session.invalidateAndCancel() }

        var best = installed
        for page in 1...maximumPages {
            let url = URL(string: "https://api.github.com/repos/\(repository)/releases?per_page=50&page=\(page)")!
            var request = URLRequest(url: url)
            request.setValue("application/vnd.github+json", forHTTPHeaderField: "Accept")
            request.setValue("2026-03-10", forHTTPHeaderField: "X-GitHub-Api-Version")
            request.setValue("GravityRush-macOS-bootstrap", forHTTPHeaderField: "User-Agent")
            let (bytes, rawResponse) = try await session.bytes(for: request)
            guard let response = rawResponse as? HTTPURLResponse, response.statusCode == 200,
                  response.url == url
            else { throw CheckError.invalidResponse }
            guard response.expectedContentLength <= Int64(maximumPageBytes) else { throw CheckError.pageTooLarge }

            var data = Data()
            for try await byte in bytes {
                guard data.count < maximumPageBytes else { throw CheckError.pageTooLarge }
                data.append(byte)
            }
            if let candidate = try newest(in: data, newerThan: best) {
                best = candidate
            }
            // Only use the Link header to detect another page, never as a URL.
            if response.value(forHTTPHeaderField: "Link")?.contains("rel=\"next\"") != true {
                return best > installed ? best : nil
            }
        }
        // A known update is useful even if the bounded scan couldn't certify
        // the latest available release. Don't report “up to date” in that case.
        guard best > installed else { throw CheckError.morePages }
        return best
    }
}

import Foundation

@main
struct ReleaseCheckTest {
    private struct Failure: Error, CustomStringConvertible {
        let description: String
    }

    private static func release(
        _ tag: String,
        draft: Bool = false,
        prerelease: Bool = false,
        assets: [String] = ["gravity-rush-macos-arm64.dmg"]
    ) -> [String: Any] {
        [
            "tag_name": tag,
            "draft": draft,
            "prerelease": prerelease,
            "assets": assets.map { ["name": $0, "browser_download_url": "https://example.invalid/download"] },
            "html_url": "https://example.invalid/malicious-release",
        ]
    }

    static func main() throws {
        let installed = ReleaseCheck.Version("0.9.1")!
        let rejected = [
            release("v99.0.0"),
            release("android-v99.0.0"),
            release("macos-v99.0.0", draft: true),
            release("macos-v98.0.0", prerelease: true),
            release("macos-v97.0.0-rc.1"),
            release("macos-v96.0.0/../../malicious"),
            release("macos-v95.0.0%2fmalicious"),
            release("macos-v94.0.0?next=https://example.invalid"),
            release("macos-v93.0.0\n"),
            release("macos-v92.0.00"),
            release("macos-v9.١.0"),
            release("macos-v999999999999999999999999999999999.0.0"),
            release("macos-v91.0.0", assets: []),
            release("macos-v90.0.0", assets: ["gravity-rush-android-arm64.apk", "gravity-rush-macos-arm64.dmg.sha256"]),
            release("macos-v0.9.1"),
            release("macos-v0.8.99"),
        ]
        let rejectedData = try JSONSerialization.data(withJSONObject: rejected)
        guard try ReleaseCheck.newest(in: rejectedData, newerThan: installed) == nil else {
            throw Failure(description: "An ineligible release was accepted")
        }

        let mixed = rejected + [release("macos-v0.9.10"), release("macos-v0.10.0"), release("macos-v0.9.2")]
        for ordered in [mixed, Array(mixed.reversed())] {
            let data = try JSONSerialization.data(withJSONObject: ordered)
            let update = try ReleaseCheck.newest(in: data, newerThan: installed)
            guard update?.releaseURL.absoluteString
                == "https://github.com/notquite28/gravity-rush-recomp/releases/tag/macos-v0.10.0"
            else { throw Failure(description: "Did not select the numeric maximum and construct its GitHub URL") }
        }

        for malformed in ["[", "{\"message\":\"rate limited\"}", "[{\"tag_name\":\"macos-v2.0.0\"}]"] {
            do {
                _ = try ReleaseCheck.newest(in: Data(malformed.utf8), newerThan: installed)
                throw Failure(description: "Malformed release response was accepted")
            } catch is DecodingError {
                // Invalid JSON and invalid release shapes must fail the check.
            }
        }
        print("ReleaseCheck tests passed")
    }
}

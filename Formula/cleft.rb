class Cleft < Formula
  desc "Create Git worktrees with copy-on-write files"
  homepage "https://cleft.arcadia.is"
  url "https://github.com/arcadia-eng/cleft/releases/download/v0.1.0/cleft-0.1.0.tar.gz"
  sha256 "5a3a1e3bfe8deeb2822e2b03a1bfe857abaeb378a69eb0dc6c501c2cefd0d098"
  license "MIT"
  head "https://github.com/arcadia-eng/cleft.git", branch: "main"

  def install
    system "make", "install", "PREFIX=#{prefix}"
  end

  test do
    report = JSON.parse(shell_output("#{bin}/cleft doctor --json"))
    assert_match(/\A\d+\.\d+\.\d+/, report.fetch("version"))
    assert_equal "cleft #{report.fetch("version")}", shell_output("#{bin}/cleft --version").strip
    assert_includes [true, false], report.fetch("cow_supported")
  end
end

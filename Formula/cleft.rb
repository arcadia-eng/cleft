class Cleft < Formula
  desc "Create Git worktrees with copy-on-write files"
  homepage "https://cleft.arcadia.is"
  url "https://github.com/arcadia-eng/cleft/releases/download/v0.2.0/cleft-0.2.0.tar.gz"
  sha256 "d1706710e29025fb8edc9498e3e5ddd1b7f8e0bcf7b47ac013a85bce1617a6ac"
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

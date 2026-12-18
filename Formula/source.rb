class Source < Formula
  desc "Create Git worktrees with copy-on-write files"
  homepage "https://source.arcadia.is"
  url "https://github.com/arcadia-eng/source/releases/download/v0.2.2/source-0.2.2.tar.gz"
  sha256 "d2294c639760806ccc6eb0cd7ba1515ba3b53cb456659d59b8987c6b458c6525"
  license "MIT"
  head "https://github.com/arcadia-eng/source.git", branch: "main"

  def install
    system "make", "install", "PREFIX=#{prefix}"
  end

  test do
    report = JSON.parse(shell_output("#{bin}/src doctor --json"))
    assert_match(/\A\d+\.\d+\.\d+/, report.fetch("version"))
    assert_equal "src #{report.fetch("version")}", shell_output("#{bin}/src --version").strip
    assert_includes [true, false], report.fetch("cow_supported")
  end
end

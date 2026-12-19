class Source < Formula
  desc "Create Git worktrees with copy-on-write files"
  homepage "https://source.arcadia.is"
  url "https://github.com/arcadia-eng/source/releases/download/v0.3.0/source-0.3.0.tar.gz"
  sha256 "2935a5e13df5f758359189f7f401ba0943757e570a116afa2f2f9154edb9be56"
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

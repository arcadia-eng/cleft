class Cleft < Formula
  desc "Create Git worktrees with copy-on-write files"
  homepage "https://cleft.arcadia.is"
  url "https://github.com/arcadia-eng/cleft/releases/download/v0.2.1/cleft-0.2.1.tar.gz"
  sha256 "974afe45e98a022b3a56756a7420fa7412d4c7bb6523214077f2157e76649646"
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

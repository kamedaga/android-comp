use strict;
use FindBin;
use warnings;
use L4::ModList;
use File::Basename qw(dirname);
my ($file, $entry, $path, $config) = @ARGV;
# Multibootは128個まで。小さな設定ファイルをまとめて渡す。
open my $out, ">", $config or die "$config: $!";
my %image = L4::ModList::get_module_entry($file, $entry, $path);
my $art = $ENV{ANDROID_ART_IMAGE} // 0;
die "ANDROID_ART_IMAGE must be 0 or 1\n" unless $art =~ /^[01]$/;
my $runtime = $art && ($ENV{ANDROID_STORAGE} // "f2fs") eq "f2fs";
my $background = $ENV{ANDROID_BG_DEXOPT} // 0;
my $package = $ENV{ANDROID_DEXOPT_PACKAGE} // "";
die "ANDROID_BG_DEXOPT must be 0 or 1\n" unless $background =~ /^[01]\z/;
die "Invalid ANDROID_DEXOPT_PACKAGE\n" if length($package) && $package !~ /^\w+(?:\.\w+)+\z/;
die "Select either a package or the background job\n" if $background && length($package);
my $dexopt = $background ? "background" : $package;
if (length($dexopt)) {
    die "Dexopt requires ANDROID_ART_IMAGE=1 and ANDROID_STORAGE=f2fs\n" unless $runtime;
    print $out "dexopt ", length($dexopt), "\n", $dexopt;
}
my @modules;
for my $m (@{$image{mods}}) {
    next if $m->{command} eq "f2fs-storage" && ($ENV{ANDROID_STORAGE} // "") eq "ram";
    next if !$runtime && $m->{command} =~ /^(?:sm-artd|artd|art_exec|dex2oat64|profman|art-build\.prop)\z/;
    next if !length($dexopt) && $m->{command} =~ /^(?:sm-shell|cmd)\z/;
    my $binary = L4::ModList::search_file_or_die($m->{command}, $path);
    if ($m->{command} eq "framework.tar" && $art) {
        my $image = dirname($binary) . "/art/framework.tar";
        die "Run tools/prepare-art.py for this framework first\n"
            unless -s $image && -M $image < -M $binary;
        $binary = $image;
        print $out "art-image 1\n1";
    }
    if ($m->{command} eq "framework.tar" && length($ENV{ANDROID_TEST_APK} // "")) {
        my $test = dirname($config) . "/test-app/framework.tar";
        system("python3", "$FindBin::Bin/../tools/test-apk.py", $binary, $ENV{ANDROID_TEST_APK}, $test) == 0
            or die "Cannot package ANDROID_TEST_APK\n";
        $binary = $test;
    }
    if ($m->{command} eq "apex.list") {
        open my $in, "<", $binary or die "$binary: $!";
        while (my $name = <$in>) {
            chomp $name;
            push @modules, L4::ModList::search_file_or_die("android-image/$name", $path);
        }
    }
    # 小さなサービス別アーカイブも設定と同様に分割して渡す。
    if (($m->{command} =~ /\.tar\z/ && -s $binary <= 3 * 1024 * 1024)
        || $m->{command} =~ /^(?:art-build\.prop|art_exec|dex2oat64|profman|sm-[\w-]+|[\w-]+\.dirs|\w+\.res|pci-\w+|webview-command-line|card-event|render-event|public\.libraries\.txt|tz_version|plat_service_contexts|apex\.list|\w+\.classpath)\z/) {
        open my $in, "<", $binary or die "$binary: $!";
        local $/;
        my $data = <$in>;
        # artd を収録しないときは検索・登録権限も配布しない。
        # 検索だけ許可すると初回の PackageManager が開始通知を待ち続ける。
        if (!$runtime && $m->{command} eq "sm-access") {
            $data =~ s/^\S+\h+u:object_r:artd_service:s0\h+.*\n//mg;
        }
        # 初回だけ多数の APK を検証する。artd の共有メモリ枠に合わせ、
        # 配布イメージに明示的な設定がなければ ART Service に並列数を渡す。
        if ($m->{command} eq "art-build.prop" && $data !~ /^pm\.dexopt\.first-boot\.concurrency=/m) {
            $data .= "pm.dexopt.first-boot.concurrency=2\n";
        }
        print $out $m->{command}, " ", length($data), "\n", $data;
        next;
    }
    my $args = $m->{cmdline};
    $args =~ s/^\S+//;
    push @modules, $binary . $args;
}
close $out or die "$config: $!";
die "Too many Multiboot modules\n" if @modules + 1 > 128;
print join(",", @modules, $config);

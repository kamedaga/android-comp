use strict;
use warnings;
use L4::ModList;
use File::Basename qw(dirname);
my ($file, $entry, $path, $config) = @ARGV;
# Multibootは128個まで。小さな設定ファイルをまとめて渡す。
open my $out, ">", $config or die "$config: $!";
my %image = L4::ModList::get_module_entry($file, $entry, $path);
my $art = $ENV{ANDROID_ART_IMAGE} // 0;
die "ANDROID_ART_IMAGE must be 0 or 1\n" unless $art =~ /^[01]$/;
my @modules;
for my $m (@{$image{mods}}) {
    my $binary = L4::ModList::search_file_or_die($m->{command}, $path);
    if ($m->{command} eq "framework.tar" && $art) {
        my $image = dirname($binary) . "/art/framework.tar";
        die "Run tools/prepare-art.py for this framework first\n"
            unless -s $image && -M $image < -M $binary;
        $binary = $image;
        print $out "art-image 1\n1";
    }
    if ($m->{command} eq "apex.list") {
        open my $in, "<", $binary or die "$binary: $!";
        while (my $name = <$in>) {
            chomp $name;
            push @modules, L4::ModList::search_file_or_die("android-image/$name", $path);
        }
    }
    # 小さなサービス別アーカイブも設定と同様に分割して渡す。
    if (($m->{command} =~ /\.tar\z/ && -s $binary <= 1024 * 1024)
        || $m->{command} =~ /^(?:sm-[\w-]+|[\w-]+\.dirs|\w+\.res|pci-\w+|card-event|render-event|public\.libraries\.txt|tz_version|plat_service_contexts|apex\.list|\w+\.classpath)\z/) {
        open my $in, "<", $binary or die "$binary: $!";
        local $/;
        my $data = <$in>;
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

with import ./config.nix;

# Three outputs where c refers to a, and a refers to b. See
# gc-temp-root-race.sh.
mkDerivation {
  name = "gc-temp-root-race";
  outputs = [
    "a"
    "b"
    "c"
  ];
  buildCommand = ''
    mkdir $a $b $c
    echo b > $b/data
    ln -s $b $a/b
    echo $a > $c/a
  '';
}

# Inventory only. Preserve the Driver Store order and spelling used by existing
# ZIPs and their SHA256.txt manifests. A matching layout does not establish trust.
function Select-WindfallRecoveryFiles([string]$Version, [object[]]$Entries) {
    $names = @('Netwtw6e.inf','Netwtw6e.cat','Netwaw14.sys')
    if ($Version -ceq '23.60.1.2') {
        # This package has Netwaw16 and no generation 18 or 20 files.
        $names += 'Netwaw16.sys'
        $generations = 14,16
    } else {
        # Preserve the existing 17-file rule for other Intel versions.
        $names += 'Netwaw18.sys','Netwaw20.sys'
        $generations = 14,16,18,20
    }
    foreach ($n in $generations) {
        $names += "IntelIHVRouter$n.dll","netwfw$n.dat","Netwtw$n.sys"
    }

    $remaining = [Collections.Generic.HashSet[string]]::new([string[]]$names, [StringComparer]::OrdinalIgnoreCase)
    $files = foreach ($entry in $Entries) {
        if ($entry.PSIsContainer -or ($entry.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            throw 'Expected a flat Intel package without links.'
        }
        # Exclude Windows-generated PNF caches from the recovery copy.
        if ($entry.Extension -ieq '.pnf') { continue }
        if (!$remaining.Remove($entry.Name)) {
            throw "Unexpected or duplicate Intel package file for $Version."
        }
        $entry
    }
    if ($remaining.Count) { throw "Incomplete Intel package for $Version." }
    return $files
}

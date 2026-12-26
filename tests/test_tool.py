#!/usr/bin/env python3
"""Tests of the senfs host tool: every command, every exit code, images inside a system disk, images a forced
stop left behind. Usage: test_tool.py SENFS TOOLSTATE   (both built by the Makefile in this directory)"""
import os, random, re, resource, shutil, signal, struct, subprocess, sys, tempfile, time, zlib

TOOL, STATE = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
OK, USAGE, NOT_FOUND, EXISTS, NO_SPACE, DAMAGED, HOST, RECOVERY = range(8)
MB = 1 << 20
checks = failed = 0
codes_seen, commands_seen = set(), set()


def check(cond, what):
    global checks, failed
    checks += 1
    if not cond:
        failed += 1
        print("FAIL line %d: %s" % (sys._getframe(1).f_lineno, what))


def run(*args, want=OK):
    """Run the tool; check the exit code and that an error is one line on stderr. Returns stdout."""
    args = [str(a) for a in args]
    p = subprocess.run([TOOL] + args, capture_output=True)
    global checks, failed
    checks += 1
    codes_seen.add(p.returncode)
    if args:
        commands_seen.add(args[0])
    lines = p.stderr.decode().splitlines()
    if p.returncode != want or (want and not (lines and all(l.startswith("senfs: ") for l in lines))) or \
            (not want and lines):
        failed += 1
        print("FAIL line %d: senfs %s: exit %d, wanted %d: %s" % (sys._getframe(1).f_lineno, " ".join(args),
                                                                  p.returncode, want, p.stderr.decode().strip()))
    return p.stdout


def blob(seed, size):
    return random.Random(seed).randbytes(size)


def write(path, data):
    with open(path, "wb") as f:
        f.write(data)
    return path


def read(path):
    with open(path, "rb") as f:
        return f.read()


def image(name, size=8 * MB):
    if os.path.exists(name):
        os.remove(name)
    run("mkfs", name, "--create", size // MB and "%dM" % (size // MB))
    return name


def tree(root):
    """What a host directory holds: relative path -> content, link target or None for a directory."""
    out = {}
    for d, dirs, files in os.walk(root):
        for n in dirs + files:
            p = os.path.join(d, n)
            rel = os.path.relpath(p, root)
            out[rel] = os.readlink(p) if os.path.islink(p) else None if os.path.isdir(p) else read(p)
    return out


def test_mkfs():
    run("mkfs", "a.img", "--create", "8M", "--label", "my disk", "--uuid", "00112233445566778899aabbccddeeff")
    check(os.path.getsize("a.img") == 8 * MB, "size of a created image")
    check(b"label my disk" in run("df", "a.img"), "label")
    check(b"uuid 00112233445566778899aabbccddeeff" in run("dump", "a.img", "--brief"), "uuid")
    check(b"ro_compat 0x2" in run("dump", "a.img"), "checksums are the default")
    run("mkfs", "a.img", "--create", "8M", want=EXISTS)
    run("mkfs", "a.img", want=EXISTS)                       # not blank: already a volume
    before = read("a.img")
    write("other.img", b"\0" * (4 * MB) + b"\0" * 5000 + b"x" + b"\0" * 100)
    run("mkfs", "other.img", want=EXISTS)                   # a byte in the last 64 KB
    write("other.img", b"\0" * (MB + 77) + b"x" + b"\0" * (4 * MB))
    run("mkfs", "other.img", want=EXISTS)                   # a byte in the first 2 MB
    check(read("a.img") == before, "a refused mkfs writes nothing")
    run("mkfs", "a.img", "--force", "--no-checksums")
    check(b"ro_compat 0x0" in run("dump", "a.img"), "--no-checksums")
    with open("sparse.img", "wb") as f:                     # what the SDK does: a bare sparse file
        f.truncate(64 * MB)
    run("mkfs", "sparse.img")
    run("check", "sparse.img")
    write("tiny.img", b"\0" * 100000)
    run("mkfs", "tiny.img", want=USAGE)
    run("mkfs", "a.img", "--force", "--label", "x" * 32, want=USAGE)
    run("mkfs", "a.img", "--force", "--uuid", "12", want=USAGE)
    run("mkfs", "missing.img", want=HOST)
    run("mkfs", "no/such/dir.img", "--create", "8M", want=HOST)


def test_put_get():
    img = image("p.img", 32 * MB)
    for i, size in enumerate([0, 1, 4095, 4096, 4097, 300000, 5 * MB + 123]):
        data = blob(i, size)
        run("put", img, write("in", data), "/f%d" % i)
        run("get", img, "/f%d" % i, "out")
        check(read("out") == data, "round trip of %d bytes" % size)
        check(run("cat", img, "/f%d" % i) == data, "cat of %d bytes" % size)
    line = run("ls", img, "/f5", "-l").decode().split()
    check(line[0] == "-0644" and line[2:5] == ["0", "0", "300000"], "default owner and mode: %s" % line)

    # Replace silently; the new file has the defaults again.
    run("put", img, write("in", b"second"), "/f5", "--uid", 1000, "--gid", 100, "--mode", "4755")
    check(run("ls", "-l", img, "/f5").decode().split()[:4] == ["-4755", "1", "1000", "100"], "owner and mode")
    run("put", img, write("in", b"third"), "/f5")
    check(run("cat", img, "/f5") == b"third", "replaced content")
    check(run("ls", "-l", img, "/f5").decode().split()[:4] == ["-0644", "1", "0", "0"], "defaults after a replace")

    # Parents.
    run("put", img, "in", "/a/b/c/file", want=NOT_FOUND)
    check(b"a\n" not in run("ls", img), "a refused put makes no directories")
    run("put", img, "in", "/a/b/c/file", "--parents", "--mode", "600")
    check(run("ls", img, "/a/b/c") == b"file\n", "file below new parents")
    check(run("ls", "-l", img, "/a").decode().split()[0] == "d0755", "mode of a created parent")
    run("put", img, "in", "/a/b/c/file2", "--parents")      # parents exist already
    run("put", img, "in", "/a/b/c/file/below", "--parents", want=NOT_FOUND)
    run("put", img, "in", "/a/b", want=EXISTS)              # a directory is in the way
    run("put", img, "in", "/", want=USAGE)
    run("put", img, "in", "relative", want=USAGE)
    run("put", img, "in", "/" + "n" * 256, want=USAGE)
    run("put", img, "in", "/" + "n" * 255)
    run("put", img, "missing", "/x", want=HOST)
    run("put", img, ".", "/x", want=HOST)                   # a directory without -r
    run("get", img, "/none", "out2", want=NOT_FOUND)
    check(not os.path.exists("out2"), "a failed get leaves no file")
    run("get", img, "/a", "out", want=EXISTS)
    check(read("out") == blob(6, 5 * MB + 123), "a failed get leaves the old host file")
    run("get", img, "/f5", "no/such/dir", want=HOST)
    check(not [n for n in os.listdir(".") if ".senfs-" in n], "no temporary host files left")
    run("check", img)
    check(b".senfs-put" not in run("ls", img), "no temporary names left")


def test_put_tree():
    img = image("t.img", 16 * MB)
    os.makedirs("src/sub/deep/er")
    os.makedirs("src/empty")
    for i in range(40):
        write("src/sub/n%02d" % i, blob(100 + i, i * 700))
    write("src/top", b"top")
    write("src/sub/deep/er/leaf", blob(7, 70000))
    os.symlink("../top", "src/sub/link")
    os.symlink("nowhere", "src/dangling")
    run("put", "-r", img, "src", "/usr/share/pkg", want=NOT_FOUND)
    run("put", "-r", img, "src", "/usr/share/pkg", "--parents", "--uid", 7, "--gid", 8, "--mode", "640")
    run("extract", img, "got")
    check(tree("got/usr/share/pkg") == tree("src"), "a tree put and extracted is the same")
    listing = run("ls", "-l", img, "/usr/share/pkg").decode().splitlines()
    check(any(l.split()[0] == "d0750" and l.split()[2:4] == ["7", "8"] and l.endswith(" sub") for l in listing),
          "directories get search permission: %s" % listing)
    check(any(l.split()[0] == "-0640" and l.endswith(" top") for l in listing), "file mode in a tree")
    check(any(l.endswith("dangling -> nowhere") for l in listing), "symlink")

    # Again over what is there: files are replaced, others stay.
    write("src/top", b"new top")
    run("put", img, "src/top", "/usr/share/pkg/extra")
    run("put", "-r", img, "src", "/usr/share/pkg")
    check(run("cat", img, "/usr/share/pkg/top") == b"new top", "file replaced by a second put -r")
    check(run("cat", img, "/usr/share/pkg/extra") == b"new top", "put -r keeps other files")
    run("put", "-r", img, "src", "/")                       # into the root
    check(run("cat", img, "/top") == b"new top", "put -r into the root")
    run("rm", "-r", img, "/sub")
    run("put", img, "src/top", "/sub")
    run("put", "-r", img, "src", "/", want=EXISTS)          # a file where the tree has a directory
    run("put", "-r", img, "src/top", "/x", want=HOST)
    os.mkfifo("src/pipe")
    run("rm", img, "/sub")
    run("put", "-r", img, "src", "/", want=HOST)            # skipped, said so, the rest copied
    check(b"n39\n" in run("ls", img, "/sub"), "the rest of the tree is there")
    run("check", img)


def test_extract_into_links():
    """Extracting over a host folder that already holds links writes through none of them."""
    img = image("elinks.img")
    for d in ("el/in/d", "el/out/t", "el/away"):
        os.makedirs(d)
    write("el/in/f", b"new")
    write("el/in/d/g", b"new")
    run("put", "-r", img, "el/in", "/t")
    write("el/away/kept", b"old")
    os.symlink("../../away/kept", "el/out/t/f")
    os.symlink("../../away", "el/out/t/d")
    run("extract", img, "el/out", want=DAMAGED)
    check(read("el/away/kept") == b"old", "a file was written through a link")
    check(not os.path.exists("el/away/g"), "a folder that is a link was entered")
    check(os.path.islink("el/out/t/f") and os.path.islink("el/out/t/d"), "the links are left as they were")


def test_names():
    img = image("n.img")
    write("in", b"data")
    run("mkdir", img, "/d")
    run("mkdir", img, "/d", want=EXISTS)
    run("mkdir", img, "/d", "-p")
    run("mkdir", img, "/x/y", want=NOT_FOUND)
    run("mkdir", img, "/x/y/z", "-p", "--uid", 5, "--gid", 6, "--mode", "1777")
    check(run("ls", "-l", img, "/x/y").decode().split()[:4] == ["d1777", "2", "5", "6"], "mkdir owner and mode")
    run("mkdir", img, "/", want=USAGE)

    run("put", img, "in", "/d/one")
    run("mv", img, "/d/one", "/d/two")
    check(run("ls", img, "/d") == b"two\n", "mv")
    run("put", img, write("in", b"other"), "/d/three")
    run("mv", img, "/d/two", "/d/three")                    # replaces a file
    check(run("cat", img, "/d/three") == b"data" and run("ls", img, "/d") == b"three\n", "mv onto a file")
    run("mv", img, "/d", "/x/y/z/moved")
    check(run("cat", img, "/x/y/z/moved/three") == b"data", "mv of a directory")
    run("mv", img, "/x", "/x/y/inside", want=USAGE)
    run("mv", img, "/none", "/z", want=NOT_FOUND)
    run("mv", img, "/x", "/none/z", want=NOT_FOUND)
    run("put", img, "in", "/file")
    run("mv", img, "/file", "/x", want=EXISTS)
    run("mv", img, "/x", "/file", want=EXISTS)

    run("chown", img, "12:4000000000", "/file")
    run("chmod", img, "2751", "/file")
    check(run("ls", "-l", img, "/file").decode().split()[:4] == ["-2751", "1", "12", "4000000000"], "chown, chmod")
    run("chown", img, "12", "/file", want=USAGE)
    run("chown", img, "a:b", "/file", want=USAGE)
    run("chown", img, "1:4294967296", "/file", want=USAGE)
    run("chown", img, "1:1", "/none", want=NOT_FOUND)
    run("chmod", img, "8", "/file", want=USAGE)
    run("chmod", img, "10000", "/file", want=USAGE)
    run("chmod", img, "644", "/none", want=NOT_FOUND)

    run("clone", img, "/file", "/copy")
    check(run("cat", img, "/copy") == b"other", "clone")
    run("clone", img, "/none", "/copy", want=NOT_FOUND)

    run("rm", img, "/x", want=EXISTS)                       # not empty
    run("rm", img, "/x", "-r")
    run("rm", img, "/x", want=NOT_FOUND)
    run("rm", img, "/", "-r", want=USAGE)
    run("rm", img, "/copy")
    run("mkdir", img, "/empty")
    run("rm", img, "/empty")
    run("rm", "-r", img, "/file")
    check(run("ls", img) == b"", "everything removed")
    run("ls", img, "/none", want=NOT_FOUND)
    run("cat", img, "/", want=EXISTS)
    run("scrub", img)
    run("check", img)


def test_command_line():
    img = image("c.img")
    run(want=USAGE)
    run("frobnicate", img, want=USAGE)
    run("ls", want=USAGE)
    run("put", img, "in", want=USAGE)
    run("ls", img, "/", "/", want=USAGE)
    run("ls", img, "--force", want=USAGE)
    run("ls", img, "--offset", want=USAGE)
    run("ls", img, "--offset", "12x", want=USAGE)
    run("ls", img, "--offset", "100", want=USAGE)
    run("ls", img, "--offset", "0", "--size", str(9 * MB), want=USAGE)
    run("put", img, "in", "/x", "--mode", "999", want=USAGE)
    run("put", img, "in", "/x", "--uid", "-1", want=USAGE)
    check(run("help").startswith(b"usage: senfs"), "help")
    write("-dash", b"dash")
    run("put", img, "--", "-dash", "/-dash")
    check(run("cat", img, "/-dash") == b"dash", "a name with a dash after --")


def test_no_space():
    img = image("s.img", 4 * MB)
    write("in", b"small")
    run("put", img, "in", "/keep")
    run("put", img, write("big", blob(1, 6 * MB)), "/big", want=NO_SPACE)
    check(run("ls", img) == b"keep\n", "a put that does not fit leaves nothing")
    run("put", img, "big", "/keep", want=NO_SPACE)
    check(run("cat", img, "/keep") == b"small", "a put that does not fit leaves the old file")
    run("check", img)                                       # and nothing for recovery to do
    n = 0
    while subprocess.run([TOOL, "put", img, write("in", blob(n, 200000)), "/fill%d" % n],
                         capture_output=True).returncode == OK:
        n += 1
    check(n >= 5, "filled with %d files" % n)
    for i in range(n):
        run("rm", img, "/fill%d" % i)                       # deleting always works
    run("put", img, "in", "/again")
    run("check", img)


def ab_disk(name, data_size=8 * MB, **change):
    """A system disk image: superblock, two slots, data partition."""
    v = dict(magic=b"C3OSDSK2", format=2, block=4096, a=MB, b=3 * MB, slot=2 * MB, off=5 * MB, size=data_size,
             flags=0)
    v.update(change)
    sb = struct.pack("<8sIIQQQQQI", v["magic"], v["format"], v["block"], v["a"], v["b"], v["slot"], v["off"],
                     v["size"], v["flags"])
    sb += struct.pack("<I", zlib.crc32(sb) ^ change.get("badcrc", 0))
    slots = blob(9, 4 * MB)
    write(name, sb.ljust(MB, b"\0") + slots + b"\0" * (8 * MB + 512))
    return name


def test_system_disk():
    disk = ab_disk("disk.img")
    system = read(disk)[:5 * MB]
    run("ls", disk, want=DAMAGED)                           # found the partition: blank
    run("mkfs", disk, "--label", "data")
    data = blob(3, 777777)
    run("put", disk, write("in", data), "/etc/file", "--parents")
    run("get", disk, "/etc/file", "out")
    check(read("out") == data, "round trip in the data partition")
    run("check", disk)
    check(read(disk)[:5 * MB] == system, "the system part of the disk is untouched")
    check(read(disk)[13 * MB:] == b"\0" * 512, "nothing behind the partition")
    where = ("--offset", 5 * MB, "--size", 8 * MB)
    check(run("ls", disk, *where) == b"etc\n", "--offset and --size")
    check(run("cat", disk, "/etc/file", "--offset", 5 * MB) == data, "--offset alone")
    run("ls", disk, "--offset", MB, want=DAMAGED)
    run("mkfs", disk, "--offset", MB, "--size", 2 * MB, want=EXISTS)     # never over a system slot by accident
    # The partition is the same as a bare image cut out of the disk.
    write("cut.img", read(disk)[5 * MB:13 * MB])
    check(run("cat", "cut.img", "/etc/file") == data, "bare image")
    # --offset works without knowing the disk layout.
    write("foreign.img", b"some other disk layout".ljust(3 * MB, b"\1") + read("cut.img"))
    run("ls", "foreign.img", want=DAMAGED)
    check(run("cat", "foreign.img", "/etc/file", "--offset", 3 * MB) == data, "foreign layout with --offset")
    run("mkfs", "foreign.img", want=EXISTS)

    # A disk that is ours but unusable is refused, never treated as a bare image, not even by mkfs --force.
    for what in (dict(magic=b"C3OSDISK"), dict(badcrc=1), dict(format=3), dict(block=512), dict(flags=1),
                 dict(off=4 * MB), dict(off=5 * MB + 512), dict(data_size=9 * MB), dict(b=2 * MB), dict(size=0)):
        disk = ab_disk("bad.img", **what)
        before = read(disk)
        run("ls", disk, want=DAMAGED)
        run("mkfs", disk, "--force", want=DAMAGED)
        check(read(disk) == before, "refused disk unchanged: %s" % what)


def test_damage():
    img = image("d.img")
    run("put", img, write("in", b"A" * 4096 + blob(5, 50000)), "/dir/bad", "--parents")
    run("put", img, write("fine", blob(6, 50000)), "/fine")
    whole = bytearray(read(img))
    at = whole.index(b"A" * 4096)
    whole[at + 5] ^= 1                                      # one bit of file data
    write(img, whole)
    run("check", img)                                       # the structure is fine
    check(b"/dir/bad" in run("scrub", img, want=DAMAGED), "scrub names the file")
    run("cat", img, "/dir/bad", want=DAMAGED)
    run("get", img, "/dir/bad", "bad", want=DAMAGED)
    check(not os.path.exists("bad"), "no partial host file from damaged data")
    check(b"/dir/bad" in run("extract", img, "saved", want=DAMAGED), "extract says what it skipped")
    check(read("saved/fine") == read("fine") and not os.path.exists("saved/dir/bad"), "extract saves the rest")
    check(b"/dir/bad" in run("repair", img, want=DAMAGED), "repair lists damaged data")
    run("put", img, "in", "/dir/bad")                       # a new copy cures it
    run("scrub", img)

    # The newest state damaged (its free-space tree): reading falls back, writing refuses, repair mends.
    root = [l for l in run("dump", img, "--brief").decode().splitlines() if "free-space tree" in l][0]
    whole = bytearray(read(img))
    block = int(root.split("root block ")[1].split(",")[0])
    whole[block * 4096:block * 4096 + 4096] = blob(8, 4096)
    write(img, whole)
    run("check", img, want=DAMAGED)
    run("put", img, "in", "/new", want=DAMAGED)
    check(read(img) == bytes(whole), "nothing written to a damaged image")
    run("repair", img, want=DAMAGED)
    check(read(img) == bytes(whole), "repair without --write writes nothing")
    run("repair", img, "--write")
    run("check", img)
    check(run("cat", img, "/dir/bad") == read("in"), "content after a repair")

    write("junk.img", blob(11, 4 * MB))
    for cmd in (["ls"], ["check"], ["df"], ["scrub"], ["dump"], ["repair"], ["extract", "x"], ["rm", "/x"]):
        run(cmd[0], "junk.img", *cmd[1:], want=DAMAGED)
    with open("blank.img", "wb") as f:
        f.truncate(4 * MB)
    run("put", "blank.img", "in", "/x", want=DAMAGED)       # put never formats
    check(read("blank.img") == b"\0" * (4 * MB), "a blank image stays blank")
    run("ls", "missing.img", want=HOST)
    run("ls", ".", want=HOST)
    os.chmod(img, 0o444)
    if os.geteuid():
        run("put", img, "in", "/x", want=HOST)
        run("ls", img)
    os.chmod(img, 0o644)


def test_old_generation():
    img = image("g.img")
    run("put", img, write("in", b"first"), "/f")
    gen = run("df", img).split()[1].decode()
    run("put", img, write("in", b"second"), "/f")
    check(run("cat", img, "/f", "--generation", gen) == b"first", "an older generation")
    check(run("cat", img, "/f") == b"second", "the newest generation")
    run("put", img, "in", "/f", "--generation", gen, want=USAGE)


def test_forced_stop():
    # What quitting a virtual machine leaves: an unfinished truncate and a deleted file that was open.
    def stopped(name):
        image(name, 16 * MB)
        run("put", name, write("in", b"kept"), "/kept")
        subprocess.run([STATE, name, "0", str(16 * MB // 4096)], check=True)
        return name

    img = stopped("k.img")
    before = read(img)
    run("check", img, want=RECOVERY)
    check(run("cat", img, "/kept") == b"kept" and run("cat", img, "/half") == b"x" * 4096, "readable as it is")
    for cmd in (["put", "in", "/new"], ["rm", "/kept"], ["mkdir", "/new"], ["mv", "/kept", "/new"],
                ["chmod", "600", "/kept"], ["chown", "1:1", "/kept"], ["clone", "/kept", "/new"]):
        run(cmd[0], img, *cmd[1:], "--no-recover", want=RECOVERY)
    check(read(img) == before, "check and --no-recover write nothing")
    run("put", img, "in", "/new")                           # recovers by itself
    run("check", img)
    check(run("ls", img) .split() and sorted(run("ls", img).split()) == [b"half", b"kept", b"new"], "after recovery")
    run("put", img, "in", "/new2", "--no-recover")          # nothing left to recover: allowed

    # The same inside a system disk.
    disk = ab_disk("kd.img")
    run("mkfs", disk)
    subprocess.run([STATE, disk, str(5 * MB), str(8 * MB // 4096)], check=True)
    run("check", disk, want=RECOVERY)
    run("put", disk, "in", "/new")
    run("check", disk)

    # Kill the tool itself in the middle of its work: the target is always whole, old or new.
    img = image("kill.img", 64 * MB)
    versions = [blob(s, 20 * MB + s) for s in (1, 2)]
    for i, v in enumerate(versions):
        write("v%d" % i, v)
    run("put", img, "v0", "/target")
    began = time.time()
    run("put", img, "v1", "/target")
    full = time.time() - began
    rng, killed, current = random.Random(5), 0, versions[1]
    for i in range(12):
        p = subprocess.Popen([TOOL, "put", img, "v%d" % (i % 2), "/target"], stderr=subprocess.DEVNULL)
        time.sleep(rng.random() * full)
        p.send_signal(signal.SIGKILL)
        killed += p.wait() == -signal.SIGKILL
        check(subprocess.run([TOOL, "check", img], capture_output=True).returncode in (OK, RECOVERY),
              "check after a kill")
        now = run("cat", img, "/target")
        check(now in (current, versions[i % 2]), "the target is whole after a kill")
        current = now
    check(killed > 0, "some runs were killed in time")
    run("put", img, "v0", "/target")
    run("get", img, "/target", "out")
    check(read("out") == versions[0], "put after the kills")
    run("check", img)
    return killed


def blocks(img, *where):
    """The volume's size as df tells it."""
    out = run("df", img, *where).decode()
    return int(re.search(r"(\d+) KiB total", out).group(1)) // 4


def set_data_size(disk, size):
    d = bytearray(read(disk))
    d[48:56] = struct.pack("<Q", size)
    d[60:64] = struct.pack("<I", zlib.crc32(bytes(d[:60])))
    write(disk, bytes(d))


def test_grow():
    note = b"warning: once grown, this disk is refused by an older SenOS"
    files = {"/a/one": blob(11, 300000), "/a/two": blob(12, 5), "/big": blob(13, 2 * MB)}

    def put_all(img):
        for path, data in files.items():
            run("put", img, write("in", data), path, "--parents")

    def intact(img, *where):
        for path, data in files.items():
            check(run("cat", img, path, *where) == data, "file unchanged: " + path)
        run("check", img, *where)

    # By one block, by more, without a size; never shorter.
    img = image("g.img")
    put_all(img)
    check(note in run("grow", img, 8 * MB + 4096), "the note about older builds")
    check(os.path.getsize(img) == 8 * MB + 4096 and blocks(img) == 2049, "one block more")
    intact(img)
    before = read(img)
    check(note not in run("grow", img), "nothing left to fill: no warning")
    check(b"nothing was written" in run("grow", img, os.path.getsize(img) + 100), "not a whole block more")
    check(read(img) == before, "a grow with nothing to do writes nothing")
    # That includes recovery, which other writing commands do first.
    write("in", b"kept")
    dirty = image("dirty.img", 16 * MB)
    subprocess.run([STATE, dirty, "0", str(16 * MB // 4096)], check=True)
    before = read(dirty)
    run("grow", dirty)
    run("grow", dirty, "8M", want=USAGE)
    check(read(dirty) == before, "an image that needs recovery is left alone when there is nothing to grow")
    os.truncate(img, 12 * MB)
    run("grow", img)
    check(blocks(img) == 3072, "fills what is there")
    before = read(img)
    for size in ("8M", "12287K", 4096):
        run("grow", img, size, want=USAGE)
    run("grow", img, "much", want=USAGE)
    run("grow", img, "24M", "--size", 12 * MB, want=USAGE)
    check(read(img) == before, "a refused grow writes nothing")
    intact(img)

    # A full volume, 128 MB to 2 GB in a sparse file; the new space takes files up to the end.
    img = image("s.img", 128 * MB)
    put_all(img)
    write("ballast", blob(14, 16 * MB))
    n = 0
    # Ever smaller files until nothing fits: few runs of the tool.
    for size in (16 * MB, MB, 64 * 1024):
        write("rest", blob(15, size))
        while subprocess.run([TOOL, "put", img, "rest", "/r%d" % n], capture_output=True).returncode == OK:
            n += 1
    run("put", img, "rest", "/more", want=NO_SPACE)
    run("grow", img, "2G")
    check(os.path.getsize(img) == 2048 * MB and blocks(img) == 524288, "2 GB")
    check(os.stat(img).st_blocks * 512 < 400 * MB, "the image stayed sparse")
    intact(img)
    for i in range(3):
        run("put", img, "ballast", "/after%d" % i)
    run("get", img, "/after2", "out")
    check(read("out") == read("ballast"), "new space in use")
    run("check", img)
    os.remove(img)

    # Never written to since mkfs, then longer: still found, at every step.
    img = image("new.img")
    run("grow", img, "16M")
    check(blocks(img) == 4096, "a fresh volume grows")
    run("check", img)

    # Stopped after the file got longer: it mounts as before, and the same command finishes.
    img = image("stop.img")
    put_all(img)
    os.truncate(img, 32 * MB)
    intact(img)
    check(blocks(img) == 2048, "old size")
    run("grow", img, "32M")
    check(blocks(img) == 8192, "finished")
    intact(img)

    # A system disk: the data partition and its superblock grow, nothing else changes.
    def system_disk():
        disk = ab_disk("g-disk.img")
        os.truncate(disk, 13 * MB)
        run("mkfs", disk)
        put_all(disk)
        return disk

    def superblock(disk):
        d = read(disk)[:64]
        check(zlib.crc32(d[:60]) == struct.unpack("<I", d[60:])[0], "disk superblock CRC")
        return d[:48], struct.unpack("<Q", d[48:56])[0], d[56:60]

    disk = system_disk()
    system, head = read(disk)[64:5 * MB], superblock(disk)
    run("grow", disk, "40M")
    after = superblock(disk)
    check(after[0] == head[0] and after[2] == head[2] and after[1] == 35 * MB, "only data_size changed")
    check(read(disk)[64:5 * MB] == system, "slots untouched")
    check(blocks(disk) == 35 * MB // 4096, "volume fills the partition")
    intact(disk)
    # Stopped between the steps.
    for data_size in (None, 35 * MB):
        disk = system_disk()
        os.truncate(disk, 40 * MB)
        if data_size:
            set_data_size(disk, data_size)
        intact(disk)
        check(blocks(disk) == 2048, "old size before the rerun")
        run("grow", disk, "40M")
        check(superblock(disk)[1] == 35 * MB and blocks(disk) == 35 * MB // 4096, "finished by the same command")
        intact(disk)
    # With --offset and --size the disk superblock is left alone.
    disk = system_disk()
    os.truncate(disk, 21 * MB)
    head = read(disk)[:5 * MB]
    run("grow", disk, "--offset", 5 * MB, "--size", 16 * MB)
    check(read(disk)[:5 * MB] == head, "--offset and --size leave the disk layout alone")
    check(blocks(disk, "--offset", 5 * MB) == 4096, "volume grown inside the given place")
    # A data partition that is not the last area is refused.
    disk = ab_disk("g-bad.img", b=16 * MB)
    before = read(disk)
    run("grow", disk, "40M", want=DAMAGED)
    check(read(disk) == before, "refused disk unchanged")

    # The warning is out before the first write: with every write of the tool made to fail, it is already there,
    # on each path (a longer file, a data partition, only the volume).
    def no_writes():
        signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
        resource.setrlimit(resource.RLIMIT_FSIZE, (0, 0))

    plain = image("w.img")
    filled = image("w2.img")
    put_all(filled)                      # never written to, the longer file would not mount: tried above
    os.truncate(filled, 16 * MB)
    disk = system_disk()
    for args in ([plain, "16M"], [filled], [disk, "40M"]):
        before = read(args[0])
        p = subprocess.run([TOOL, "grow"] + args, capture_output=True, preexec_fn=no_writes)
        check(p.returncode == HOST and p.stdout.startswith(note), "warned before writing: %s: %d %s %s" %
              (args, p.returncode, p.stdout, p.stderr))
        check(read(args[0]) == before, "nothing could be written")

    # In use by another program: refused. Needing recovery: the rule of the other writing commands.
    img = image("locked.img")
    before = read(img)
    holder = subprocess.Popen([sys.executable, "-c", "import fcntl,sys\nf=open(sys.argv[1],'rb')\n"
                               "fcntl.lockf(f, fcntl.LOCK_SH, 1, 100)\nprint(flush=True)\nsys.stdin.read()", img],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    holder.stdout.readline()
    run("grow", img, "16M", want=HOST)
    holder.communicate()
    check(read(img) == before, "a locked image is left alone")
    image(img, 16 * MB)
    subprocess.run([STATE, img, "0", str(16 * MB // 4096)], check=True)
    before = read(img)
    run("grow", img, "32M", "--no-recover", want=RECOVERY)
    check(read(img) == before, "--no-recover writes nothing")
    run("grow", img, "32M")
    run("check", img)


def main():
    work = tempfile.mkdtemp(prefix="senfs-tool-")
    os.chdir(work)
    try:
        for t in (test_mkfs, test_put_get, test_put_tree, test_extract_into_links, test_names, test_command_line, test_no_space,
                  test_system_disk, test_damage, test_old_generation,
                  test_grow):
            t()
        killed = test_forced_stop()
    finally:
        os.chdir("/")
        shutil.rmtree(work)
    check(codes_seen >= set(range(8)), "every exit code was produced: %s" % sorted(codes_seen))
    listed = {l.split()[0] for l in subprocess.run([TOOL, "help"], capture_output=True).stdout.decode().splitlines()
              if " IMAGE" in l and l.startswith("  ")}
    check(listed <= commands_seen, "every command was run; missing: %s" % sorted(listed - commands_seen))
    print("test_tool: %d commands, exit codes %s, %d runs killed in the middle; %d checks, %d failed"
          % (len(listed), sorted(codes_seen), killed, checks, failed))
    return 1 if failed else 0


sys.exit(main())

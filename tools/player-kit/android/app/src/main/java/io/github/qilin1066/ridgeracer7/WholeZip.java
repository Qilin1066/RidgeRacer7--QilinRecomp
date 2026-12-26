package io.github.qilin1066.ridgeracer7;

import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.io.PushbackInputStream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

// A zip read as it comes, that also knows whether it is all there. ZipInputStream takes one cut off exactly
// between two files (a copy that stopped, a download that didn't finish) for a shorter, whole one, and half of
// the saves were restored as if they were all. A whole zip has its list of files after the last of them, so
// looking for one more never meets the end of the input; in a cut one it does.
final class WholeZip extends ZipInputStream {
    private boolean ended, any;
    WholeZip(InputStream from) {
        super(from);
        in = new PushbackInputStream(from, 512) {  // (what the class itself puts there)
            @Override public int read(byte[] to, int at, int most) throws IOException {
                int n = super.read(to, at, most);
                ended |= n < 0;
                return n;
            }
        };
    }
    @Override public ZipEntry getNextEntry() throws IOException {
        ended = false;  // (only the search for one more counts)
        ZipEntry entry = super.getNextEntry();
        any |= entry != null;
        return entry;
    }
    // After the last entry: that it was the last one. A file that is no zip at all isn't this class's to judge.
    void check() throws EOFException {
        if (ended && any) throw new EOFException("cut off between two files");
    }
}

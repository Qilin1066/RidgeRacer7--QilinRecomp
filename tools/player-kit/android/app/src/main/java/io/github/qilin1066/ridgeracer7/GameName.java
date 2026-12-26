package io.github.qilin1066.ridgeracer7;

import android.content.ContentResolver;
import android.content.res.AssetFileDescriptor;
import android.net.Uri;
import android.os.CancellationSignal;
import android.provider.DocumentsContract;
import java.io.IOException;
import java.io.InputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.Locale;

// Which game a PS3 folder is, by its PARAM.SFO, before the gigabytes beside it are copied: another game's was copied
// whole and only then refused. A folder where it isn't found, or can't be read, goes on, and is checked after.
final class GameName {
    private GameName() {}

    static void check(ContentResolver resolver, Uri tree, String folder, CancellationSignal stop) throws IOException {
        DocumentTree.Entry sfo = null;
        for (DocumentTree.Entry entry : DocumentTree.children(resolver, tree, folder)) {
            if (!entry.folder && entry.name.equalsIgnoreCase("PARAM.SFO")) sfo = entry;
            if (entry.folder && entry.name.equalsIgnoreCase("PS3_GAME"))
                for (DocumentTree.Entry inside : DocumentTree.children(resolver, tree, entry.id))
                    if (!inside.folder && inside.name.equalsIgnoreCase("PARAM.SFO")) sfo = inside;
        }
        if (sfo == null || sfo.size > 1 << 20) return;
        byte[] data = new byte[1 << 16];
        int have = 0;
        try (AssetFileDescriptor file = resolver.openAssetFileDescriptor(DocumentsContract.buildDocumentUriUsingTree(tree, sfo.id), "r", stop)) {
            if (file == null) return;
            try (InputStream in = file.createInputStream()) {
                for (int n; have < data.length && (n = in.read(data, have, data.length - have)) != -1;) have += n;
            }
        }
        String title = text(data, have, "TITLE"), id = text(data, have, "TITLE_ID");
        if (title.isEmpty() || title.replace(" ", "").toUpperCase(Locale.ROOT).equals("RIDGERACER7") || id.equals("BLUS30001") || id.equals("BLJS10001") || id.equals("BCES00009")) return;
        throw new IOException("This is another game (" + title.replace('\n', ' ') + (id.isEmpty() ? "" : ", " + id) + "). Choose the folder of Ridge Racer 7.");
    }

    // A text of a PARAM.SFO by its name; "" if it has none, or is damaged.
    static String text(byte[] data, int have, String name) {
        ByteBuffer sfo = ByteBuffer.wrap(data, 0, have).order(ByteOrder.LITTLE_ENDIAN);
        if (have < 20 || sfo.getInt(0) != 0x46535000) return "";
        int keys = sfo.getInt(8), values = sfo.getInt(12), count = sfo.getInt(16);
        for (int i = 0; i < count && i < 256 && 20 + 16 * (i + 1) <= have; ++i) {
            int entry = 20 + 16 * i;
            long key = (long) keys + (sfo.getShort(entry) & 0xFFFF), at = (long) values + sfo.getInt(entry + 12), size = sfo.getInt(entry + 4);
            if (!name.equals(ended(data, key, have)) || at < 0 || size < 0 || at + size > have) continue;
            return ended(data, at, at + size);
        }
        return "";
    }

    private static String ended(byte[] data, long from, long to) {
        if (from < 0 || from > to) return "";
        int end = (int) from;
        while (end < to && data[end] != 0) ++end;
        return new String(data, (int) from, end - (int) from, StandardCharsets.UTF_8);
    }
}

package io.github.qilin1066.ridgeracer7;

import android.content.ContentResolver;
import android.content.res.AssetFileDescriptor;
import android.database.Cursor;
import android.net.Uri;
import android.os.Bundle;
import android.os.CancellationSignal;
import android.os.SystemClock;
import android.provider.DocumentsContract;
import android.provider.DocumentsContract.Document;
import java.io.IOException;
import java.io.InputStream;
import java.io.InterruptedIOException;
import java.io.OutputStream;
import java.nio.file.DirectoryStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.function.LongConsumer;

// The chosen folder, on this device or in an app that keeps it online, listed and copied. One directory's list is open at
// a time. Hidden entries and names with separators are skipped.
final class DocumentTree {
    static final class Entry {
        final String id, name;
        final boolean folder;
        final long size, changed;  // as the provider says, or -1 when it doesn't

        Entry(String id, String name, boolean folder, long size, long changed) {
            this.id = id;
            this.name = name;
            this.folder = folder;
            this.size = size;
            this.changed = changed;
        }
    }
    private static final class Folder {
        final String id;
        final Path path;
        final String place;  // in the copy, as CopyMarks names it: "" or "PS3_GAME/"

        Folder(String id, Path path, String place) {
            this.id = id;
            this.path = path;
            this.place = place;
        }
    }

    private static final long LISTING = 60_000;  // how long a folder may take to be listed, in milliseconds
    private static final long INTERVAL = 64L << 20;  // progress is said this often

    private DocumentTree() {}

    static List<Entry> children(ContentResolver resolver, Uri tree, String parent) throws IOException {
        Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, parent);
        String[] columns = { Document.COLUMN_DOCUMENT_ID, Document.COLUMN_DISPLAY_NAME, Document.COLUMN_MIME_TYPE, Document.COLUMN_SIZE,
            Document.COLUMN_LAST_MODIFIED };
        // A folder kept online may be given in part, with a mark that the rest is still being fetched: taken as it was,
        // the disc was copied without those files.
        for (long end = SystemClock.elapsedRealtime() + LISTING;;) {
            try (Cursor cursor = resolver.query(children, columns, null, null, null)) {
                if (cursor == null) throw new IOException(LostSource.TEXT);
                Bundle about = cursor.getExtras();
                String error = about == null ? null : about.getString(DocumentsContract.EXTRA_ERROR);
                if (error != null) throw new IOException("The chosen folder can't be read whole: " + error);
                if (about == null || !about.getBoolean(DocumentsContract.EXTRA_LOADING)) return entries(cursor);
            }
            if (SystemClock.elapsedRealtime() > end)
                throw new IOException("The app this folder is in is still fetching its list of files. Check your connection, or copy the folder to this device first, then try again.");
            try {
                Thread.sleep(500);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                throw new InterruptedIOException("Stopped.");
            }
        }
    }

    // By the columns' names: some apps give their own columns in their own order, whatever is asked for.
    private static List<Entry> entries(Cursor cursor) throws IOException {
        List<Entry> entries = new ArrayList<>();
        int idAt = cursor.getColumnIndex(Document.COLUMN_DOCUMENT_ID), nameAt = cursor.getColumnIndex(Document.COLUMN_DISPLAY_NAME),
            mimeAt = cursor.getColumnIndex(Document.COLUMN_MIME_TYPE), sizeAt = cursor.getColumnIndex(Document.COLUMN_SIZE),
            changedAt = cursor.getColumnIndex(Document.COLUMN_LAST_MODIFIED);
        if (idAt < 0 || nameAt < 0 || mimeAt < 0)
            throw new IOException("The app this folder is in doesn't list its files. Copy the folder to this device first, then choose it there.");
        while (cursor.moveToNext()) {
            String id = cursor.getString(idAt), name = cursor.getString(nameAt), mime = cursor.getString(mimeAt);
            if (id == null || name == null || name.isEmpty() || name.startsWith(".") || name.contains("/")) continue;
            long size = sizeAt < 0 || cursor.isNull(sizeAt) ? -1 : cursor.getLong(sizeAt);
            long changed = changedAt < 0 || cursor.isNull(changedAt) ? -1 : cursor.getLong(changedAt);
            entries.add(new Entry(id, name, Document.MIME_TYPE_DIR.equals(mime), size, changed));
        }
        return entries;
    }

    // What the folder lacks to be played (DiscNeeds), or null.
    static String needs(ContentResolver resolver, Uri tree, String folder) throws IOException {
        boolean image = false;
        for (Entry entry : children(resolver, tree, folder)) image |= !entry.folder && entry.name.toLowerCase(java.util.Locale.ROOT).contains(".iso");
        // (Each folder is listed once: a cloud folder's app takes its time over every one.)
        Map<String, List<Entry>> listed = new HashMap<>();
        return DiscNeeds.problem(path -> has(resolver, tree, folder, path, listed), image);
    }

    // The game's folder in the one chosen (DiscNeeds.discFolder).
    static String discFolder(ContentResolver resolver, Uri tree, String chosen) throws IOException {
        List<String> inside = new ArrayList<>();
        for (Entry entry : children(resolver, tree, chosen)) if (entry.folder && inside.size() < 200) inside.add(entry.id);
        return DiscNeeds.discFolder(chosen, inside, folder -> {
            stopIfAsked();
            return has(resolver, tree, folder, "PS3_GAME", new HashMap<>());
        });
    }

    private static boolean has(ContentResolver resolver, Uri tree, String folder, String path, Map<String, List<Entry>> listed) throws IOException {
        int slash = path.indexOf('/');
        String name = slash < 0 ? path : path.substring(0, slash);
        if (!listed.containsKey(folder)) listed.put(folder, children(resolver, tree, folder));
        for (Entry entry : listed.get(folder)) {
            if (!DiscNeeds.is(entry.name, name)) continue;
            if (slash < 0 || (entry.folder && has(resolver, tree, entry.id, path.substring(slash + 1), listed))) return true;
        }
        return false;
    }

    private static void stopIfAsked() throws InterruptedIOException {
        if (Thread.currentThread().isInterrupted()) throw new InterruptedIOException("Stopped.");
    }

    // The folder's files, all together, as far as their provider says.
    static long size(ContentResolver resolver, Uri tree, String folder) throws IOException {
        ArrayDeque<String> pending = new ArrayDeque<>();
        Set<String> seen = new HashSet<>();
        pending.push(folder);
        long all = 0;
        while (!pending.isEmpty()) {
            stopIfAsked();
            String at = pending.pop();
            if (!seen.add(at)) throw new IOException("A folder points back to one of its parents.");
            for (Entry entry : children(resolver, tree, at)) {
                if (at.equals(folder) && DiscNeeds.leftOut("", entry.name)) continue;
                if (entry.folder) pending.push(entry.id);
                else all += Math.max(entry.size, 0);
            }
        }
        return all;
    }

    // `into` is there already, `marks` begun: a file that an earlier copy of the same folder has whole isn't read again.
    // `stop` reaches the app a file is in, which may be fetching the whole of it before it answers.
    static void copy(ContentResolver resolver, Uri tree, String folder, Path into, CopyMarks marks, CancellationSignal stop,
            LongConsumer progress) throws IOException {
        ArrayDeque<Folder> pending = new ArrayDeque<>();
        Set<String> seen = new HashSet<>();
        byte[] buffer = new byte[1024 * 1024];
        long copied = 0;
        pending.push(new Folder(folder, into, ""));
        while (!pending.isEmpty()) {
            Folder at = pending.pop();
            if (!seen.add(at.id)) throw new IOException("A folder points back to one of its parents: " + at.path.getFileName());
            List<Entry> entries = children(resolver, tree, at.id);
            entries.removeIf(entry -> DiscNeeds.leftOut(at.place, entry.name));
            Set<String> names = new HashSet<>();
            for (Entry entry : entries)
                if (!names.add(DiscNeeds.name(at.place, entry.name))) throw new IOException("The chosen folder contains two entries named " + entry.name + ".");
            // What an earlier copy brought and the folder no longer has.
            try (DirectoryStream<Path> before = Files.newDirectoryStream(at.path)) {
                for (Path one : before) if (!names.contains(one.getFileName().toString())) DiscImport.remove(one);
            }
            for (Entry entry : entries) {
                stopIfAsked();
                String name = DiscNeeds.name(at.place, entry.name);
                Path target = at.path.resolve(name);
                String place = at.place + name;
                if (entry.folder) {
                    Files.createDirectories(target);
                    pending.push(new Folder(entry.id, target, place + "/"));
                    continue;
                }
                if (marks.has(place, entry.size, entry.changed)) {
                    copied += entry.size;
                    continue;
                }
                Files.deleteIfExists(target);  // (cut off part way)
                long start = copied;
                Uri document = DocumentsContract.buildDocumentUriUsingTree(tree, entry.id);
                try (AssetFileDescriptor file = resolver.openAssetFileDescriptor(document, "r", stop)) {
                    if (file == null) throw new IOException("Cannot open " + entry.name + ".");
                    try (InputStream in = file.createInputStream();
                         OutputStream out = Files.newOutputStream(target, StandardOpenOption.CREATE_NEW, StandardOpenOption.WRITE)) {
                        for (int n; (n = in.read(buffer)) != -1;) {
                            stopIfAsked();
                            out.write(buffer, 0, n);
                            long before = copied / INTERVAL;
                            copied += n;
                            if (copied / INTERVAL != before) progress.accept(copied);
                        }
                    }
                }
                // An online folder's provider can end a file early (the download dropped): the short copy was kept, and the
                // game then stopped on it. (A size of 0 with bytes behind it is a provider that doesn't know it.)
                if (entry.size > 0 && copied - start != entry.size)
                    throw new IOException(entry.name + " came through cut short (" + (copied - start) + " of " + entry.size
                        + " bytes). Check it is fully downloaded to this device, then try again.");
                marks.add(place, copied - start, entry.changed);
            }
        }
    }
}

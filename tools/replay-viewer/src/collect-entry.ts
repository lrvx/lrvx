// Walk a dropped file or folder and collect its files. Each file gets a
// `webkitRelativePath` like the file picker sets, so both ways of opening
// a folder look the same to the loader.

export async function collectEntry(entry: FileSystemEntry, prefix: string, out: File[]): Promise<void> {
  if (entry.isFile) {
    const file = await new Promise<File>((res, rej) => (entry as FileSystemFileEntry).file(res, rej));
    Object.defineProperty(file, 'webkitRelativePath', { value: prefix + file.name, configurable: true });
    out.push(file);
  } else if (entry.isDirectory) {
    const reader = (entry as FileSystemDirectoryEntry).createReader();
    // One call returns a part of the folder (100 entries in Chromium).
    // An empty list means that there are no more.
    for (;;) {
      const entries: FileSystemEntry[] = await new Promise((res, rej) => reader.readEntries(res, rej));
      if (entries.length === 0) break;
      for (const child of entries) {
        await collectEntry(child, prefix + entry.name + '/', out);
      }
    }
  }
}

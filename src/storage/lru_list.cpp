#include "quicksilver/storage/lru_list.h"

namespace quicksilver {

void LruList::add(Entry& entry) {
    entry.newer = nullptr;
    entry.older = newest_;
    (newest_ != nullptr ? newest_->newer : oldest_) = &entry;
    newest_ = &entry;
}

void LruList::touch(Entry& entry) {
    if (&entry != newest_) {
        remove(entry);
        add(entry);
    }
}

void LruList::remove(Entry& entry) {
    (entry.newer != nullptr ? entry.newer->older : newest_) = entry.older;
    (entry.older != nullptr ? entry.older->newer : oldest_) = entry.newer;
    entry.newer = nullptr;
    entry.older = nullptr;
}

}  // namespace quicksilver

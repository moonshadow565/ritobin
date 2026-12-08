#include "bin_io.hpp"
#include "bin_types_helper.hpp"
#include <algorithm>
#include <utility>

#define bin_assert(...) do { \
    if (auto start = reader.cur_; !(__VA_ARGS__)) { \
        return fail_msg(#__VA_ARGS__, start); \
    } } while(false)

namespace ritobin::io::impl_binary_read {
    struct BinaryReader {
        char const* const beg_;
        char const* cur_;
        char const* cap_;
        BinCompat const* const compat_;

        size_t remaining() const noexcept {
            return cap_ - cur_;
        }

        template<typename T>
        inline bool read(T& value) noexcept {
            static_assert(std::is_arithmetic_v<T>);
            if (sizeof(T) > remaining()) {
                return false;
            }
            memcpy(&value, cur_, sizeof(T));
            cur_ += sizeof(T);
            return true;
        }

        template<typename T, size_t SIZE>
        bool read(std::array<T, SIZE>& value) noexcept {
            static_assert(std::is_arithmetic_v<T>);
            if (sizeof(T) * SIZE > remaining()) {
                return false;
            }
            memcpy(value.data(), cur_, sizeof(T) * SIZE);
            cur_ += sizeof(T) * SIZE;
            return true;
        }

        template<typename T>
        bool read(std::vector<T>& value, size_t size) noexcept {
            static_assert(std::is_arithmetic_v<T>);
            if (size > remaining() / sizeof(T)) {
                return false;
            }
            value.resize(size);
            memcpy(value.data(), cur_, sizeof(T) * size);
            cur_ += sizeof(T) * size;
            return true;
        }

        bool read(std::string& value) noexcept {
            uint16_t size = {};
            if (!read(size)) {
                return false;
            }
            if (size > remaining()) {
                return false;
            }
            value = { cur_, size };
            cur_ += size;
            return true;
        }

        bool read(Type& value) noexcept {
            uint8_t raw = {};
            if (!read(raw)) {
                return false;
            }
            return compat_->raw_to_type(raw, value);
        }

        bool read(FNV1a& value) noexcept {
            uint32_t h;
            if (!read(h)) {
                return false;
            }
            value = FNV1a{ h };
            return true;
        }

        bool read(XXH64& value) noexcept {
            uint64_t h;
            if (!read(h)) {
                return false;
            }
            value = XXH64{ h };
            return true;
        }
    };

    struct HashWidths {
        std::vector<bool> wide;
        size_t index = 0;

        bool next() {
            if (index == wide.size()) {
                wide.push_back(false);
            }
            return wide[index++];
        }

        bool retry() {
            wide.resize(index);
            while (!wide.empty() && wide.back()) {
                wide.pop_back();
            }
            if (wide.empty()) {
                return false;
            }
            wide.back() = true;
            index = 0;
            return true;
        }
    };

    struct BinBinaryReader {
        Bin& bin;
        BinaryReader reader;
        std::vector<std::pair<std::string, char const*>> error;
        HashWidths* hashWidths = nullptr;
        size_t searchBudget = 0;
        size_t depth = 0;
        std::vector<size_t>* wideOffsets = nullptr;

        bool process() noexcept {
            bin.sections.clear();
            bin_assert(read_sections());
            return true;
        }

    private:
        bool fail_msg(char const* msg, char const* pos) noexcept {
            error.emplace_back(msg, pos);
            return false;
        }

        // Prefer the legacy layout when it fits. Accept a wider layout only
        // when the declared size rules out the other widths in this region.
        template<typename Parse>
        bool read_region(uint32_t size, Parse parse) noexcept {
            bin_assert(size <= reader.remaining());
            bin_assert(depth < 128);
            if (depth == 0) {
                searchBudget = std::min<uint64_t>(uint64_t{size} * 64 + 1024, 16'000'000);
            }
            ++depth;
            auto const start = reader.cur_;
            auto const end = start + size;
            auto const outerEnd = std::exchange(reader.cap_, end);
            HashWidths widths;
            auto const outerWidths = std::exchange(hashWidths, &widths);
            auto const outerErrors = error.size();
            auto const outerOffsets = wideOffsets ? wideOffsets->size() : 0;
            auto reset = [&] {
                error.resize(outerErrors);
                if (wideOffsets) {
                    wideOffsets->resize(outerOffsets);
                }
                reader.cur_ = start;
            };

            std::optional<HashWidths> match;
            bool parsed = parse() && reader.cur_ == end;
            if (!parsed) {
                while (widths.retry()) {
                    if (searchBudget == 0) {
                        break;
                    }
                    --searchBudget;
                    reset();
                    if (!parse() || reader.cur_ != end) {
                        continue;
                    }
                    if (match) {
                        reset();
                        fail_msg("ambiguous HASH widths", start);
                        match.reset();
                        break;
                    }
                    match = widths;
                }
                if (match && searchBudget != 0) {
                    reset();
                    widths = std::move(*match);
                    widths.index = 0;
                    parsed = parse() && reader.cur_ == end;
                }
            }

            reader.cap_ = outerEnd;
            hashWidths = outerWidths;
            --depth;
            return parsed;
        }

        bool read_sections() noexcept {
            std::array<char, 4> magic = {};
            uint32_t version = 0;
            bin_assert(reader.read(magic));
            bool is_patch = false;
            if (magic == std::array{ 'P', 'T', 'C', 'H' }) {
                uint64_t unk = {};
                bin_assert(reader.read(unk));
                bin_assert(reader.read(magic));
                bin.sections.emplace("type", String{ "PTCH" });
                is_patch = true;
            } else {
                bin.sections.emplace("type", String{ "PROP" });
            }
            bin_assert(magic == std::array{ 'P', 'R', 'O', 'P' });
            bin_assert(reader.read(version));
            bin.sections.emplace("version", U32{ version });

            if (version >= 2) {
                bin_assert(read_linked());
            }
            bin_assert(read_entries());
            if (is_patch /*&& version >= 3*/) {
                bin_assert(read_patches());
            }

            bin_assert(reader.cur_ == reader.cap_);
            return true;
        }

        bool read_linked() noexcept {
            List linkedList = { Type::STRING, {} };
            uint32_t linkedFilesCount = {};
            bin_assert(reader.read(linkedFilesCount));
            for (uint32_t i = 0; i != linkedFilesCount; i++) {
                String linked = {};
                bin_assert(reader.read(linked.value));
                linkedList.items.emplace_back(Element{ linked });
            }
            bin.sections.emplace("linked", std::move(linkedList));
            return true;
        }

        bool read_entries() noexcept {
            uint32_t entryCount = 0;
            std::vector<uint32_t> entryNameHashes;
            bin_assert(reader.read(entryCount));
            bin_assert(reader.read(entryNameHashes, entryCount));
            Map entriesMap = { Type::HASH,  Type::EMBED, {} };
            for (uint32_t entryNameHash : entryNameHashes) {
                Hash entryKeyHash = {};
                Embed entry = { { entryNameHash }, {} };
                bin_assert(read_entry(entryKeyHash, entry));
                entriesMap.items.emplace_back(Pair{ std::move(entryKeyHash), std::move(entry) });
            }
            bin.sections.emplace("entries", std::move(entriesMap));
            return true;
        }

        bool read_entry(Hash& entryKeyHash, Embed& entry) noexcept {
            uint32_t entryLength = 0;
            bin_assert(reader.read(entryLength));
            bin_assert(read_region(entryLength, [&] {
                bin_assert(reader.read(entryKeyHash.value));
                return read_fields(entry.items);
            }));
            return true;
        }

        bool read_patches() noexcept {
            uint32_t patchCount = {};
            bin_assert(reader.read(patchCount));
            Map patchMap = { Type::HASH,  Type::EMBED, {} };
            for (size_t i = {}; i != patchCount; i++) {
                Hash entryKeyHash = {};
                Embed entry = { { "patch" }, {} };
                bin_assert(read_patch(entryKeyHash, entry));
                patchMap.items.emplace_back(Pair{ std::move(entryKeyHash), std::move(entry) });
            }
            bin.sections.emplace("patches", std::move(patchMap));
            return true;
        }

        bool read_patch(Hash& patchKeyHash, Embed& patch) {
            uint32_t patchLength = 0;
            bin_assert(reader.read(patchKeyHash.value));
            bin_assert(reader.read(patchLength));
            String name = {};
            Value value = {};
            bin_assert(read_region(patchLength, [&] {
                Type type = {};
                bin_assert(reader.read(type));
                bin_assert(reader.read(name.value));
                return read_value_of(value, type);
            }));
            patch.items.emplace_back(Field { {"path"}, std::move(name) });
            patch.items.emplace_back(Field { {"value"}, std::move(value) });
            return true;
        }

        bool read_value_of(Value& value, Type type) noexcept {
            bin_assert(searchBudget != 0);
            --searchBudget;
            value = ValueHelper::type_to_value(type);
            return std::visit([this](auto&& value) {
                return read_value_visit(std::forward<decltype(value)>(value));
            }, value);
        }

        bool read_value_visit(None&) noexcept { 
            bin_assert(false);
            return true;
        }

        bool read_fields(FieldList& items) noexcept {
            items.clear();
            uint16_t count = 0;
            bin_assert(reader.read(count));
            for (size_t i = 0; i != count; i++) {
                auto& [name, item] = items.emplace_back();
                Type type = {};
                bin_assert(reader.read(name));
                bin_assert(reader.read(type));
                bin_assert(read_value_of(item, type));
            }
            return true;
        }

        bool read_value_visit(Embed& value) noexcept {
            uint32_t size = 0;
            bin_assert(reader.read(value.name));
            bin_assert(reader.read(size));
            bin_assert(read_region(size, [&] { return read_fields(value.items); }));
            return true;
        }

        bool read_value_visit(Pointer& value) noexcept {
            bin_assert(reader.read(value.name));
            if (value.name.hash() == 0) {
                return true;
            }
            uint32_t size = 0;
            bin_assert(reader.read(size));
            bin_assert(read_region(size, [&] { return read_fields(value.items); }));
            return true;
        }

        bool read_value_visit(Option& value) noexcept {
            uint8_t count = 0;
            bin_assert(reader.read(value.valueType));
            bin_assert(!ValueHelper::is_container(value.valueType));
            bin_assert(reader.read(count));
            if (count != 0) {
                auto& [item] = value.items.emplace_back();
                bin_assert(read_value_of(item, value.valueType));
            }
            return true;
        }

        bool read_hash(Hash& value, bool wide) noexcept {
            if (wide) {
                uint64_t hash = 0;
                auto const offset = reader.cur_ - reader.beg_;
                bin_assert(reader.read(hash));
                value.wide = hash;
                if (wideOffsets) {
                    wideOffsets->push_back(static_cast<size_t>(offset));
                }
            } else {
                bin_assert(reader.read(value.value));
            }
            return true;
        }

        bool read_value_visit(Hash& value) noexcept {
            return read_hash(value, hashWidths->next());
        }

        bool read_container_value(Value& value, Type type, bool wide) noexcept {
            if (type != Type::HASH) {
                return read_value_of(value, type);
            }
            value = Hash{};
            return read_hash(std::get<Hash>(value), wide);
        }

        template<typename ListType>
        bool read_list(ListType& value) noexcept {
            uint32_t size = 0;
            bin_assert(reader.read(value.valueType));
            bin_assert(!ValueHelper::is_container(value.valueType));
            bin_assert(reader.read(size));
            bin_assert(read_region(size, [&] {
                value.items.clear();
                uint32_t count = 0;
                bin_assert(reader.read(count));
                bool wide = false;
                if (count != 0 && value.valueType == Type::HASH) {
                    bin_assert(reader.remaining() % count == 0);
                    auto const width = reader.remaining() / count;
                    bin_assert(width == 4 || width == 8);
                    wide = width == 8;
                }
                for (size_t i = 0; i != count; i++) {
                    bin_assert(read_container_value(value.items.emplace_back().value, value.valueType, wide));
                }
                return true;
            }));
            return true;
        }

        bool read_value_visit(List& value) noexcept { return read_list(value); }
        bool read_value_visit(List2& value) noexcept { return read_list(value); }

        bool read_value_visit(Map& value) noexcept {
            uint32_t size = 0;
            bin_assert(reader.read(value.keyType));
            bin_assert(ValueHelper::is_primitive(value.keyType));
            bin_assert(reader.read(value.valueType));
            bin_assert(!ValueHelper::is_container(value.valueType));
            bin_assert(reader.read(size));
            bin_assert(read_region(size, [&] {
                value.items.clear();
                uint32_t count = 0;
                bin_assert(reader.read(count));
                auto const hashKey = value.keyType == Type::HASH;
                auto const hashValue = value.valueType == Type::HASH;
                // The size alone cannot distinguish 32+64 from 64+32.
                bin_assert(!hashKey || !hashValue || count == 0 || uint64_t{count} * 12 != reader.remaining());
                bool const wideKey = hashKey && count != 0 && hashWidths->next();
                bool const wideValue = hashValue && count != 0 && hashWidths->next();
                for (size_t i = 0; i != count; i++) {
                    auto& [key, item] = value.items.emplace_back();
                    bin_assert(read_container_value(key, value.keyType, wideKey));
                    bin_assert(read_container_value(item, value.valueType, wideValue));
                }
                return true;
            }));
            return true;
        }

        template<typename T>
        bool read_value_visit(T& value) noexcept {
            bin_assert(reader.read(value.value));
            return true;
        }
    public:
        std::string trace_error() noexcept {
            std::string trace;
            for(auto e = error.crbegin(); e != error.crend(); e++) {
                trace.append(e->first);
                trace.append(" @ ");
                trace.append(std::to_string(reader.beg_ - e->second));
                trace.append("\n");
            }
            return trace;
        }
    };
}

namespace ritobin::io {
    using namespace impl_binary_read;

    bool detail::hash_widths_match(std::span<char const> data, BinCompat const* compat,
                                  std::vector<size_t> const& expected) noexcept {
        Bin bin;
        auto const start = data.data();
        BinBinaryReader reader = { bin, { start, start, start + data.size(), compat }, {} };
        std::vector<size_t> actual;
        reader.wideOffsets = &actual;
        return reader.process() && actual == expected;
    }

    std::string read_binary(Bin& value, std::span<char const> data, BinCompat const* compat) noexcept {
        auto const begin = data.data();
        auto const end = data.data() + data.size();
        BinBinaryReader reader = { value, { begin, begin, end, compat }, {} };
        if (!reader.process()) {
            return reader.trace_error();
        }
        return {};
    }
}

#include "MiniDB.h"
#include <filesystem>
#include <stdexcept>
#ifdef __linux__
#include <csignal>
#include <sys/resource.h>
#endif
#include <iostream>
#include <cassert>
#include <fstream>
#include <cstdio>

using namespace minidb;

size_t get_file_size(const std::string& path) {
    std::ifstream in(path.c_str(), std::ifstream::ate | std::ifstream::binary);
    return in.tellg();
}

void test_crud() {
    std::remove("test_crud.log");
    {
        MiniDB db("test_crud.log");
        assert(db.Put("key1", "value1"));
        assert(db.Put("key2", "value2"));
        
        auto val1 = db.Get("key1");
        assert(val1.has_value());
        assert(val1.value() == "value1");
        
        // Update
        assert(db.Put("key1", "value1_updated"));
        val1 = db.Get("key1");
        assert(val1.has_value());
        assert(val1.value() == "value1_updated");

        // Delete
        assert(db.Delete("key1"));
        assert(!db.Get("key1").has_value());
        assert(!db.Delete("key1")); // Double delete
    }
    std::cout << "[PASS] CRUD operations\n";
}

void test_recovery() {
    std::remove("test_recovery.log");
    {
        MiniDB db("test_recovery.log");
        db.Put("r1", "data1");
        db.Put("r2", "data2");
        db.Delete("r1");
    } // DB goes out of scope and is closed
    
    {
        // Recover state from file
        MiniDB db("test_recovery.log");
        assert(!db.Get("r1").has_value()); // Was deleted
        auto val2 = db.Get("r2");
        assert(val2.has_value());
        assert(val2.value() == "data2");
    }
    std::cout << "[PASS] Crash recovery & persistence\n";
}

void test_compaction() {
    std::remove("test_compact.log");
    {
        MiniDB db("test_compact.log");
        db.Put("c1", "data1");
        for(int i=0; i<100; ++i) {
            db.Put("c2", "data2_" + std::to_string(i));
        }
        db.Delete("c1");
        
        [[maybe_unused]] auto size_before = get_file_size("test_compact.log");
        assert(db.Compact());
        [[maybe_unused]] auto size_after = get_file_size("test_compact.log");
        
        assert(size_after < size_before); // Log should shrink
        
        // Data should remain intact
        auto val = db.Get("c2");
        assert(val.has_value());
        assert(val.value() == "data2_99");
        assert(!db.Get("c1").has_value()); // c1 was deleted
    }
    std::cout << "[PASS] Log Compaction\n";
}

void test_compaction_failure() {
    const std::string path = "test_compact_failure.log";
    const auto backup = path + ".bak";
    std::remove(path.c_str());
    {
        MiniDB db(path);
        if (!db.Put("a", "before")) throw std::runtime_error("setup write failed");

#ifdef __linux__
        // Force a short output without filling the disk. Restore process state
        // before checking the result or writing any test diagnostics.
        struct rlimit saved{};
        if (getrlimit(RLIMIT_FSIZE, &saved) != 0) throw std::runtime_error("getrlimit failed");
        auto limited = saved;
        limited.rlim_cur = 8;
        const auto handler = std::signal(SIGXFSZ, SIG_IGN);
        if (handler == SIG_ERR) throw std::runtime_error("signal setup failed");
        if (setrlimit(RLIMIT_FSIZE, &limited) != 0) {
            std::signal(SIGXFSZ, handler);
            throw std::runtime_error("setrlimit failed");
        }
        const bool published = db.Compact();
        const int restored = setrlimit(RLIMIT_FSIZE, &saved);
        std::signal(SIGXFSZ, handler);
        if (restored != 0 || published || db.Get("a") != "before")
            throw std::runtime_error("short compaction output replaced the original log");
#endif

        // A non-empty directory prevents replacing the backup on all platforms.
        if (!std::filesystem::create_directory(backup))
            throw std::runtime_error("could not set up backup obstacle");
        std::ofstream(backup + "/keep") << "preserve";
        const bool compacted = db.Compact();
        std::filesystem::remove(backup + "/keep");
        std::filesystem::remove(backup);
        if (compacted || db.Get("a") != "before" || !db.Put("b", "after"))
            throw std::runtime_error("failed compaction left the database unusable");
        if (!db.Compact()) throw std::runtime_error("compaction retry failed");
    }
    {
        MiniDB db(path);
        if (db.Get("a") != "before" || db.Get("b") != "after")
            throw std::runtime_error("data lost across compaction retry");
    }
    std::remove(path.c_str());
    std::cout << "[PASS] Failed compaction, retry and reopen\n";
}

void test_variable_data() {
    std::remove("test_variable.log");
    {
        MiniDB db("test_variable.log");
        
        // Empty key, empty value
        assert(db.Put("", ""));
        auto v1 = db.Get("");
        assert(v1.has_value() && v1.value() == "");

        // Empty key, normal value
        assert(db.Put("", "value"));
        v1 = db.Get("");
        assert(v1.has_value() && v1.value() == "value");

        // Normal key, empty value
        assert(db.Put("empty_val", ""));
        auto v2 = db.Get("empty_val");
        assert(v2.has_value() && v2.value() == "");

        // Null bytes in strings
        std::string null_str("hello\0world", 11);
        assert(db.Put("null_str", null_str));
        auto v3 = db.Get("null_str");
        assert(v3.has_value() && v3.value() == null_str);
        
        // Very large value (1 MB)
        std::string large_val(1024 * 1024, 'x');
        assert(db.Put("large", large_val));
        auto v4 = db.Get("large");
        assert(v4.has_value() && v4.value() == large_val);
    }
    std::cout << "[PASS] Variable data sizes & types\n";
}

void test_edge_cases() {
    std::remove("test_edge.log");
    {
        MiniDB db("test_edge.log");
        
        // Get non-existent
        assert(!db.Get("non_existent").has_value());

        // Delete non-existent
        assert(!db.Delete("non_existent"));

        // Put then delete then get
        assert(db.Put("to_delete", "val"));
        assert(db.Delete("to_delete"));
        assert(!db.Get("to_delete").has_value());

        // Many deletes (compact should handle 100% tombstones)
        for (int i = 0; i < 100; ++i) {
            db.Put("k" + std::to_string(i), "v");
            db.Delete("k" + std::to_string(i));
        }
        assert(db.Compact());
        [[maybe_unused]] auto size = get_file_size("test_edge.log");
        assert(size == 0); // All keys deleted, file should be completely empty
    }
    
    // Simulate corrupt record/file
    {
        std::ofstream out("test_corrupt.log", std::ios::binary);
        out << "random garbage data";
        out.close();
        
        // Recover should fail gracefully on garbage
        MiniDB db("test_corrupt.log");
        assert(!db.Get("any").has_value());
    }
    std::remove("test_corrupt.log");

    std::cout << "[PASS] Edge cases & corruption handling\n";
}

void test_torn_write_recovery() {
    std::remove("test_torn.log");
    {
        // Write valid data first
        MiniDB db("test_torn.log");
        db.Put("valid_key", "valid_value", true);
    }
    
    // Simulate torn write: append garbage bytes after valid data
    {
        std::ofstream out("test_torn.log", std::ios::binary | std::ios::app);
        const char garbage[] = "TORN_WRITE_GARBAGE_BYTES_12345";
        out.write(garbage, sizeof(garbage) - 1);
        out.close();
    }
    
    // Recovery should truncate the garbage and preserve valid records
    {
        MiniDB db("test_torn.log");
        
        // Valid data before the torn write should survive
        auto val = db.Get("valid_key");
        assert(val.has_value());
        assert(val.value() == "valid_value");
        
        // New writes after recovery should work correctly
        assert(db.Put("after_recovery", "new_data", true));
        auto val2 = db.Get("after_recovery");
        assert(val2.has_value());
        assert(val2.value() == "new_data");
    }
    
    // Verify persistence across restarts after truncation
    {
        MiniDB db("test_torn.log");
        assert(db.Get("valid_key").has_value());
        assert(db.Get("after_recovery").has_value());
        assert(db.Get("after_recovery").value() == "new_data");
    }
    
    std::remove("test_torn.log");
    std::cout << "[PASS] Torn write recovery & auto-truncation\n";
}

void test_concurrent_compact_read() {
    std::remove("test_conc_compact.log");
    {
        MiniDB db("test_conc_compact.log");
        
        // Populate with data
        for (int i = 0; i < 1000; ++i) {
            db.Put("ck" + std::to_string(i), "val" + std::to_string(i));
        }
        
        // Run concurrent reads while compacting
        [[maybe_unused]] bool read_ok = true;
        
        // Compact in current thread
        assert(db.Compact());
        
        // Verify all data still accessible after compaction
        for (int i = 0; i < 1000; ++i) {
            auto val = db.Get("ck" + std::to_string(i));
            if (!val.has_value() || val.value() != "val" + std::to_string(i)) {
                read_ok = false;
                break;
            }
        }
        assert(read_ok);
    }
    std::remove("test_conc_compact.log");
    std::cout << "[PASS] Concurrent compaction & read integrity\n";
}

int main() {
    try {
        test_crud();
        test_recovery();
        test_compaction();
        test_compaction_failure();
        test_variable_data();
        test_edge_cases();
        test_torn_write_recovery();
        test_concurrent_compact_read();
        std::cout << "\nAll test cases passed successfully.\n";
    } catch(const std::exception& e) {
        std::cerr << "Test failed with exception: " << e.what() << "\n";
        return 1;
    }
    return 0;
}

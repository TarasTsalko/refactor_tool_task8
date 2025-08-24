#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

// TODO: В идеале нужно выделить код анализатора в отдельную библиотеку в CMake
//       и написать тесты с использованием gmock, подключая библиотеку напрямую.
//       Из-за ограниченности времени тесты реализованы через запуск утилиты с помощью exec().

// Вспомогательная функция: запуск команды и получение результата
std::string exec(const std::string_view cmd) {
    std::array<char, 128> buffer;
    std::string result;
    // Используем лямбду — она не наследует атрибуты pclose
    auto closer = [](FILE *fp) { pclose(fp); };
    std::unique_ptr<FILE, decltype(closer)> pipe(popen(cmd.data(), "r"), closer);
    if (!pipe)
        throw std::runtime_error("popen() failed!");
    while (fgets(buffer.data(), buffer.size(), pipe.get()) != nullptr) {
        result += buffer.data();
    }
    return result;
}

// Вспомогательная функция: прочитать файл целиком
std::string read_file(const std::string_view path) {
    std::ifstream file(path.data());
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

// Находит путь к refactor_tool (в ./build/refactor_tool или ../build/refactor_tool)
std::filesystem::path find_refactor_tool() {
    namespace fs = std::filesystem;

    // Кандидаты на расположение исполняемого файла
    std::vector<fs::path> candidates = {fs::current_path() / "build" / "refactor_tool",
                                        fs::current_path() / ".." / "build" / "refactor_tool"};

    for (const auto &path : candidates) {
        if (fs::exists(path) && fs::is_regular_file(path)) {
            return path;
        }
    }

    throw std::runtime_error("refactor_tool не найден. Проверь, что он собран и лежит в ./build или ../build");
}

// Относительная временная директория
const std::filesystem::path temp_dir = "test_tmp";

class RefactorToolTest : public ::testing::Test {
protected:
    void SetUp() override { std::filesystem::create_directories(temp_dir); }

    void TearDown() override {
        // std::filesystem::remove_all(temp_dir);
    }

    void run_refactor_tool(const std::string &input_code, const std::string &expected_output) {
        namespace fs = std::filesystem;

        // Получаем путь к инструменту
        const auto tool_path = find_refactor_tool();

        const std::string input_path = tool_path.parent_path() / temp_dir / "input.cpp";
        const std::string expected_path = tool_path.parent_path() / temp_dir / "expected.cpp";
        // Записываем входной файл
        std::ofstream(input_path) << input_code;
        std::ofstream(expected_path) << expected_output;

        // Запускаем refactoring_tool
        const std::string cmd = fs::weakly_canonical(tool_path).string() + " " + input_path + " --";

        // Запускаем рефакторинг
        try {
            exec(cmd);
        } catch (const std::exception &e) {
            FAIL() << "Ошибка при запуске команды: " << e.what() << "\nКоманда: " << cmd;
        }
        // Читаем изменённый файл
        std::string actual_output;
        if (std::filesystem::exists(input_path)) {
            actual_output = read_file(input_path);
        } else {
            FAIL() << "Output file was not created!";
        }

        // Сравниваем
        EXPECT_EQ(actual_output, read_file(expected_path));
    }
};

TEST_F(RefactorToolTest, AddsOverride) {
    const std::string input = R"(
    class Base {
    public:
        virtual ~Base() {}
        virtual void foo() {}
    };
    class Derived : public Base {
    public:
        void foo() {}
    };
    )";

    const std::string expected = R"(
    class Base {
    public:
        virtual ~Base() {}
        virtual void foo() {}
    };
    class Derived : public Base {
    public:
        void foo() override {}
    };
    )";

    run_refactor_tool(input, expected);
}

TEST_F(RefactorToolTest, AddsOverrideForMultipleMethods) {
    const std::string input = R"(
    class Base {
    public:
        virtual void foo() {}
        virtual int bar(int x) { return x; }
        virtual ~Base() {}
    };

    class Derived : public Base {
    public:
        void foo() {}
        int bar(int x) { return x * 2; }
    };
    )";

    const std::string expected = R"(
    class Base {
    public:
        virtual void foo() {}
        virtual int bar(int x) { return x; }
        virtual ~Base() {}
    };

    class Derived : public Base {
    public:
        void foo() override {}
        int bar(int x)  override { return x * 2; }
    };
    )";

    run_refactor_tool(input, expected);
}

TEST_F(RefactorToolTest, DoesNotAddOverrideIfAlreadyPresent) {
    const std::string input = R"(
    class Base {
    public:
        virtual ~Base() {}
        virtual void foo() {}
        virtual void bar() {}
    };

    class Derived : public Base {
    public:
        void foo() override {}
        void bar() override {}
    };
    )";

    // Ожидаем: код не изменится
    const std::string expected = input;

    run_refactor_tool(input, expected);
}

TEST_F(RefactorToolTest, AddsOverrideInMultipleInheritance) {
    const std::string input = R"(
    class Interface1 {
    public:
        virtual void method1() = 0;
        virtual ~Interface1() {}
    };

    class Interface2 {
    public:
        virtual void method2() = 0;
        virtual ~Interface2() {}
    };

    class Implementation : public Interface1, public Interface2 {
    public:
        void method1() {}
        void method2() {}
    };
    )";

    const std::string expected = R"(
    class Interface1 {
    public:
        virtual void method1() = 0;
        virtual ~Interface1() {}
    };

    class Interface2 {
    public:
        virtual void method2() = 0;
        virtual ~Interface2() {}
    };

    class Implementation : public Interface1, public Interface2 {
    public:
        void method1() override {}
        void method2() override {}
    };
    )";

    run_refactor_tool(input, expected);
}

TEST_F(RefactorToolTest, MakesDestructorVirtualIfInherited) {
    const std::string input = R"(
    class Base {
    public:
        ~Base() {}
    };

    class Derived : public Base {
    public:
        ~Derived() {}
    };
    )";

    const std::string expected = R"(
    class Base {
    public:
        virtual ~Base() {}
    };

    class Derived : public Base {
    public:
        ~Derived() {}
    };
    )";

    run_refactor_tool(input, expected);
}

TEST_F(RefactorToolTest, DoesNotModifyIfDestructorAlreadyVirtual) {
    const std::string input = R"(
    class Base {
    public:
        virtual ~Base() {}
    };

    class Derived : public Base {
    public:
        ~Derived() {}
    };
    )";

    const std::string expected = input;  // Не должно измениться

    run_refactor_tool(input, expected);
}

TEST_F(RefactorToolTest, NoVirtualDestructorAddedIfNoInheritance) {
    const std::string input = R"(
    class Standalone {
    public:
        ~Standalone() {}
    };

    void use() {
        Standalone s;
    }
    )";

    const std::string expected = input;

    run_refactor_tool(input, expected);
}

TEST_F(RefactorToolTest, AddsReferenceToConstAuto) {
    const std::string input = R"(
    #include <vector>
    #include <iostream>

    struct CustomType {
        int id;
    };

    void test() {
        std::vector<CustomType> vec = {{1}, {2}};
        for (const auto x : vec) {
            std::cout << x.id;
        }
    }
    )";

    const std::string expected = R"(
    #include <vector>
    #include <iostream>

    struct CustomType {
        int id;
    };

    void test() {
        std::vector<CustomType> vec = {{1}, {2}};
        for (const auto& x : vec) {
            std::cout << x.id;
        }
    }
    )";

    run_refactor_tool(input, expected);
}

TEST_F(RefactorToolTest, AddsReferenceToExplicitType) {
    const std::string input = R"(
    #include <vector>
    #include <iostream>

    struct CustomType {
        int id;
    };

    void test() {
        std::vector<CustomType> vec = {{1}, {2}};
        for (const CustomType x : vec) {
            std::cout << x.id;
        }
    }
    )";

    const std::string expected = R"(
    #include <vector>
    #include <iostream>

    struct CustomType {
        int id;
    };

    void test() {
        std::vector<CustomType> vec = {{1}, {2}};
        for (const CustomType& x : vec) {
            std::cout << x.id;
        }
    }
    )";

    run_refactor_tool(input, expected);
}

TEST_F(RefactorToolTest, AddsReferenceToDecltype) {
    const std::string input = R"(
    #include <vector>
    #include <iostream>

    struct CustomType {
        int id;
    };

    void test() {
        std::vector<CustomType> vec = {{1}, {2}};
        for (const decltype(vec)::value_type x : vec) {
            std::cout << x.id;
        }
    }
    )";

    const std::string expected = R"(
    #include <vector>
    #include <iostream>

    struct CustomType {
        int id;
    };

    void test() {
        std::vector<CustomType> vec = {{1}, {2}};
        for (const decltype(vec)::value_type& x : vec) {
            std::cout << x.id;
        }
    }
    )";

    run_refactor_tool(input, expected);
}

TEST_F(RefactorToolTest, NoReferenceForFundamentalType) {
    const std::string input = R"(
    #include <vector>
    #include <iostream>

    void test() {
        std::vector<int> ints = {1, 2, 3};
        for (const int x : ints) {
            std::cout << x;
        }
    }
    )";

    const std::string expected = input;  // Не должно измениться

    run_refactor_tool(input, expected);
}

TEST_F(RefactorToolTest, DoesNotModifyIfReferenceAlreadyPresent) {
    const std::string input = R"(
    #include <vector>
    #include <iostream>

    struct CustomType {
        int id;
    };

    void test() {
        std::vector<CustomType> vec = {{1}, {2}};
        for (const auto &x : vec) {
            std::cout << x.id;
        }
    }
    )";

    const std::string expected = input;

    run_refactor_tool(input, expected);
}
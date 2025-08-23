#include "clang/ASTMatchers/ASTMatchFinder.h"
#include "clang/ASTMatchers/ASTMatchers.h"
#include "clang/Frontend/FrontendActions.h"
#include "clang/Rewrite/Core/Rewriter.h"
#include "clang/Tooling/CommonOptionsParser.h"
#include "clang/Tooling/Refactoring.h"
#include "clang/Tooling/Tooling.h"
#include "llvm/Support/CommandLine.h"

#include "RefactorTool.h"

using namespace clang;
using namespace clang::ast_matchers;
using namespace clang::tooling;

static llvm::cl::OptionCategory ToolCategory("refactor-tool options");

// Метод run вызывается для каждого совпадения с матчем.
// Мы проверяем тип совпадения по bind-именам и применяем рефакторинг.
void RefactorHandler::run(const MatchFinder::MatchResult &Result) {
    auto &Diag = Result.Context->getDiagnostics();
    auto &SM = *Result.SourceManager;  // Получаем SourceManager для проверки isInMainFile

    if (const auto *Dtor = Result.Nodes.getNodeAs<CXXDestructorDecl>("no_virtual_dtor")) {
        handle_nv_dtor(Dtor, Diag, SM);
    }

    if (const auto *Method = Result.Nodes.getNodeAs<CXXMethodDecl>("methodDecl");
        Method && Method->size_overridden_methods() > 0 && !Method->hasAttr<OverrideAttr>()) {
        handle_miss_override(Method, Diag, SM);
    }

    if (const auto *LoopVar = Result.Nodes.getNodeAs<VarDecl>("VarDecl")) {
        handle_crange_for(LoopVar, Diag, SM);
    }
}

SourceLocation findOverrideInsertionLoc(const CXXMethodDecl *Method, const SourceManager &SM, const LangOptions &LO) {
    SourceLocation StartLoc = Method->getNameInfo().getEndLoc();
    SourceLocation EndLoc = Method->getSourceRange().getEnd();

    CharSourceRange Range = CharSourceRange::getCharRange(StartLoc, EndLoc);
    StringRef Text = Lexer::getSourceText(Range, SM, LO);

    size_t RParenPos = Text.rfind(')');
    if (RParenPos == StringRef::npos)
        return SourceLocation();

    SourceLocation SearchLoc = StartLoc.getLocWithOffset(RParenPos + 1);

    Token Tok;
    while (true) {
        if (Lexer::getRawToken(SearchLoc, Tok, SM, LO, /*IgnoreWhiteSpace=*/true))
            return SearchLoc;  // fallback

        StringRef TokText =
            Lexer::getSourceText(CharSourceRange::getTokenRange(Tok.getLocation(), Tok.getEndLoc()), SM, LO);

        // Если уже есть override или final — не вставляем
        if (TokText == "override" || TokText == "final")
            return SourceLocation();  // уже есть

        // Если это const/volatile/noexcept — пропускаем
        if (TokText == "const" || TokText == "volatile" || TokText == "noexcept" || TokText == "throw") {
            SearchLoc = Tok.getEndLoc();
            continue;
        }

        // Если это =, {, ; — вставляем перед
        if (TokText == "=" || TokText == "{" || Tok.is(tok::semi)) {
            return Tok.getLocation();
        }

        // Если это другой идентификатор — странно, но выходим
        break;
    }

    return SearchLoc;
}

SourceLocation findInsertionLocForDestructor(const CXXRecordDecl *Class, const SourceManager &SM,
                                             const LangOptions &LO) {

    // Получаем позицию открывающей фигурной скобки '{' тела класса
    // Получаем позицию закрывающей фигурной скобки '}' тела класса
    const SourceLocation LBraceLoc = Class->getBraceRange().getBegin();
    const SourceLocation RBraceLoc = Class->getBraceRange().getEnd();

    // Проверяем, что обе позиции валидны (не нулевые)
    // Если скобки не найдены (например, класс без тела), выходим
    if (!LBraceLoc.isValid() || !RBraceLoc.isValid())
        return SourceLocation();

    SourceLocation CurrentLoc = LBraceLoc.getLocWithOffset(1);
    SourceLocation acessModifierLoc;

    while (CurrentLoc.isValid() && CurrentLoc < RBraceLoc) {
        Token Tok;
        if (Lexer::getRawToken(CurrentLoc, Tok, SM, LO, /*IgnoreWhiteSpace=*/true)) {
            break;
        }

        const StringRef text =
            Lexer::getSourceText(CharSourceRange::getTokenRange(Tok.getLocation(), Tok.getEndLoc()), SM, LO);

        if (text.find("public") != StringRef::npos || text.find("private") != StringRef::npos ||
            text.find("protected") != StringRef::npos) {
            const SourceLocation ColonLoc = Tok.getEndLoc();
            Token Colon;
            if (!Lexer::getRawToken(ColonLoc, Colon, SM, LO) && Colon.is(tok::colon)) {
                acessModifierLoc = Colon.getEndLoc();
            }
        }

        CurrentLoc = Tok.getEndLoc();
    }

    // Если нашли public, private, protected: — вставляем в его начало
    if (acessModifierLoc.isValid()) {
        return acessModifierLoc;
    }

    // Иначе — после {
    return LBraceLoc.getLocWithOffset(1);
}

bool needsExplicitVirtualDestructor(const CXXRecordDecl *Class) {
    if (!Class->hasDefinition())
        return false;

    for (const auto &Base : Class->bases()) {
        const CXXRecordDecl *BaseDecl = Base.getType()->getAsCXXRecordDecl();
        if (!BaseDecl)
            continue;

        // Ищем виртуальный деструктор в базовом классе
        const CXXDestructorDecl *Dtor = BaseDecl->getDestructor();
        if (Dtor && Dtor->isVirtual()) {
            // Проверим, есть ли у текущего класса **явный** деструктор
            for (const auto *Method : Class->methods()) {
                if (const auto *D = dyn_cast<CXXDestructorDecl>(Method)) {
                    if (!D->isImplicit()) {
                        // Уже есть явный деструктор — возможно, уже помечен override?
                        return false;
                    }
                }
            }
            // Нет явного деструктора → нужен
            return true;
        }
    }

    return false;
}

std::string generateDestructorDeclaration(const CXXRecordDecl *Class) {
    std::string Name = Class->getNameAsString();
    return "\n    ~" + Name + "() override = default;";
}

// todo: необходимо реализовать обработку случая невиртуального деструктора
void RefactorHandler::handle_nv_dtor(const CXXDestructorDecl *Dtor, DiagnosticsEngine &Diag, SourceManager &SM) {

    const auto *Parent = Dtor->getParent();

    for (const auto &BaseSpecifier : Parent->bases()) {
        const Type *BaseType = BaseSpecifier.getType().getTypePtrOrNull();
        if (!BaseType)
            continue;

        const CXXRecordDecl *BaseRecord = BaseType->getAsCXXRecordDecl();
        if (!BaseRecord || !BaseRecord->hasDefinition())
            continue;

        const CXXDestructorDecl *BaseDtor = BaseRecord->getDestructor();

        // Проверяем, виртуальный ли деструктор у базового класса
        const bool isVirtual = BaseDtor && BaseDtor->isVirtual();

        if (isVirtual)
            continue;

        SourceLocation Loc = BaseRecord->getLocation();
        if (Loc.isInvalid())
            continue;

        // Используем offset как уникальный идентификатор
        const unsigned RawLoc = Loc.getRawEncoding();

        // Проверяем, не вывели ли мы уже предупреждение для этого базового класса
        if (virtualDtorLocations.find(RawLoc) != virtualDtorLocations.end()) {
            continue;  // уже обработано
        }

        // Добавляем в set, чтобы не обрабатывать снова
        virtualDtorLocations.insert(RawLoc);

        // === Исправление ===
        const SourceLocation InsertLoc = findInsertionLocForDestructor(BaseRecord, SM, Rewrite.getLangOpts());

        if (!InsertLoc.isValid()) {
            continue;
        }

        bool failed;
        if (!BaseDtor) {
            // Деструктора нет → добавляем: virtual ~ClassName() = default;
            std::string fixText = "virtual ~" + BaseRecord->getNameAsString() + "() = default;";
            failed = Rewrite.InsertText(InsertLoc, fixText, /*InsertAfter=*/true, /*IndentNewLines=*/true);
            if (failed) {
                llvm::errs() << "Ошибка вставки деструктора в класс '" << BaseRecord->getName() << "'\n";
            }
        } else {
            // Деструктор есть, но не virtual → добавляем `virtual` перед ним
            SourceLocation DtorStartLoc = BaseDtor->getBeginLoc();
            if (DtorStartLoc.isValid()) {
                // Вставляем `virtual ` в начало объявления деструктора
                failed = Rewrite.InsertText(BaseDtor->getBeginLoc(), "virtual ", /*InsertAfter=*/false);
                if (failed)
                    llvm::errs() << "Ошибка вставки 'virtual' в деструктор класса '" << BaseRecord->getName() << "'\n";
            }
        }

        unsigned DiagID = Diag.getCustomDiagID(DiagnosticsEngine::Remark,
                                               "базовый класс '%0' не имеет виртуального деструктора, что может "
                                               "привести к undefined behaviour при удалении через базовый указатель");

        Diag.Report(Loc, DiagID) << BaseRecord->getName();
    }
}

// todo: необходимо реализовать обработку случая отсутствие override
void RefactorHandler::handle_miss_override(const CXXMethodDecl *Method, DiagnosticsEngine &Diag, SourceManager &SM) {
    const CXXRecordDecl *Class = dyn_cast<CXXRecordDecl>(Method->getDeclContext());
    if (!Class || !Class->hasDefinition())
        return;

    const auto *Destructor = dyn_cast<CXXDestructorDecl>(Method);
    unsigned DiagID;

    if (!Destructor || !Destructor->isImplicit()) {
        DiagID = Diag.getCustomDiagID(DiagnosticsEngine::Remark,
                                      "Объявлен переопределяет виртуальный метод, но не помечен override");
        Diag.Report(Method->getLocation(), DiagID);

        // Вставляем 'override'
        const LangOptions &LO = Method->getASTContext().getLangOpts();
        SourceLocation InsertLoc = findOverrideInsertionLoc(Method, SM, LO);
        if (InsertLoc.isValid()) {
            const bool failed = Rewrite.InsertText(InsertLoc, " override", true, false);
            if (!failed) {
                DiagID = Diag.getCustomDiagID(DiagnosticsEngine::Remark, "ключевое слово 'override' добавлено");
                Diag.Report(Method->getLocation(), DiagID);
            }
            // todo: else
        }

    } else {
        // Случай: неявный деструктор, но базовый имеет виртуальный деструктор
        if (needsExplicitVirtualDestructor(Class)) {
            DiagID = Diag.getCustomDiagID(DiagnosticsEngine::Remark,
                                          "класс '%0' наследуется от базового с виртуальным деструктором, "
                                          "но не объявляет деструктор явно. Добавлен явный деструктор с override.");
            Diag.Report(Class->getLocation(), DiagID) << Class->getName();
        }
        const LangOptions &LO = Method->getASTContext().getLangOpts();
        SourceLocation InsertLoc = findInsertionLocForDestructor(Class, SM, LO);
        if (InsertLoc.isValid()) {
            const std::string Decl = generateDestructorDeclaration(Class);
            bool failed = Rewrite.InsertText(InsertLoc, Decl, true, false);
            if (!failed) {
                DiagID =
                    Diag.getCustomDiagID(DiagnosticsEngine::Remark, "явный деструктор с override и = default добавлен");
                Diag.Report(Class->getLocation(), DiagID);
            }
        }
    }
}

// todo: необходимо реализовать обработку случая отсутствие & в range-for
void RefactorHandler::handle_crange_for(const VarDecl *LoopVar, DiagnosticsEngine &Diag, SourceManager &SM) {

    QualType VarType = LoopVar->getType();
    assert(!VarType->isReferenceType());

    // Работаем с типом без квалификаторов, чтобы проверить, фундаментальный ли он
    const QualType UnqualifiedPointee = VarType.getUnqualifiedType();

    if (UnqualifiedPointee->isFundamentalType())
        return;

    const TypeSourceInfo *TSI = LoopVar->getTypeSourceInfo();
    if (!TSI)
        return;
    // Получаем конец локации
    const SourceLocation TypeEndLoc = TSI->getTypeLoc().getEndLoc();
    if (TypeEndLoc.isInvalid())
        return;

    // Используем Lexer, чтобы получить позицию сразу после токена (с учётом пробелов, макросов и т.п.)
    const SourceLocation InsertLoc = Lexer::getLocForEndOfToken(TypeEndLoc, 0, SM, LangOptions());
    if (InsertLoc.isInvalid())
        return;

    // Определяем, нужно ли добавлять 'const': если тип уже const-qualified — не добавляем
    const std::string suffix = VarType.isConstQualified() ? "&" : " const&";

    const bool failed = Rewrite.InsertText(InsertLoc, suffix, /*InsertAfter=*/true, /*IndentNewLines=*/true);
    // по документации, то true это ошибка
    if (failed) {
        llvm::errs() << "Не удалось вставить квалификатор ссылки для переменной цикла '" << LoopVar->getName() << "'\n";
        return;
    }

    const std::string newTypeName =
        VarType.getUnqualifiedType().getAsString() + (suffix == " const&" ? " const&" : "&");

    const unsigned DiagID = Diag.getCustomDiagID(DiagnosticsEngine::Remark, "переменная '%0' заменена на ссылку: '%1'");
    Diag.Report(LoopVar->getLocation(), DiagID) << LoopVar->getName() << newTypeName;
}

// todo: ниже необходимо реализовать матчеры для поиска узлов AST
// note: синтаксис написания матчеров точно такой же как и для использования clang-query
/*
    Пример того, как может выглядеть реализация:
    auto AllClassesMatcher()
    {
        return cxxRecordDecl().bind("classDecl");
    }
*/

auto NvDtorMatcher() {
    return cxxDestructorDecl(isExpansionInMainFile(),           // только в основном файле
                             ofClass(cxxRecordDecl(hasAnyBase(  // есть хотя бы один базовый класс
                                 anyOf(isPublic(), isProtected(), isPrivate())))))
        .bind("no_virtual_dtor");
}

auto NoOverrideMatcher() {

    return cxxMethodDecl(isExpansionInMainFile(), isOverride(), unless(hasAttr(attr::Override)), isDefinition(),
                         ofClass(cxxRecordDecl(isDefinition(), unless(isImplicit()), unless(isTemplateInstantiation()),
                                               unless(isLambda()))))
        .bind("methodDecl");
}

auto NoRefConstVarInRangeLoopMatcher() {
    // todo: замените код ниже, на свою реализацию, необходимо реализовать матчеры для поиска range-for без &
    return cxxForRangeStmt(isExpansionInMainFile(),
                           hasLoopVariable(varDecl(hasType(qualType(unless(referenceType())))).bind("VarDecl")));
}

// Конструктор принимает Rewriter для изменения кода.
ComplexConsumer::ComplexConsumer(Rewriter &Rewrite) : Handler(Rewrite) {
    // Создаем MatchFinder и добавляем матчеры.
    Finder.addMatcher(NvDtorMatcher(), &Handler);
    Finder.addMatcher(NoOverrideMatcher(), &Handler);
    Finder.addMatcher(NoRefConstVarInRangeLoopMatcher(), &Handler);
}

// Метод HandleTranslationUnit вызывается для каждого файла.
void ComplexConsumer::HandleTranslationUnit(ASTContext &Context) { Finder.matchAST(Context); }

std::unique_ptr<ASTConsumer> CodeRefactorAction::CreateASTConsumer(CompilerInstance &CI, StringRef file) {
    RewriterForCodeRefactor.setSourceMgr(CI.getSourceManager(), CI.getLangOpts());
    return std::make_unique<ComplexConsumer>(RewriterForCodeRefactor);
}

bool CodeRefactorAction::BeginSourceFileAction(CompilerInstance &CI) {
    // Инициализируем Rewriter для рефакторинга.
    RewriterForCodeRefactor.setSourceMgr(CI.getSourceManager(), CI.getLangOpts());
    return true;  // Возвращаем true, чтобы продолжить обработку файла.
}

void CodeRefactorAction::EndSourceFileAction() {
    // Применяем изменения в файле.
    if (RewriterForCodeRefactor.overwriteChangedFiles()) {
        llvm::errs() << "Error applying changes to files.\n";
    }
}

int main(int argc, const char **argv) {
    // Парсер опций: Обрабатывает флаги командной строки, компиляционные базы данных.
    auto ExpectedParser = CommonOptionsParser::create(argc, argv, ToolCategory);
    if (!ExpectedParser) {
        llvm::errs() << ExpectedParser.takeError();
        return 1;
    }
    CommonOptionsParser &OptionsParser = ExpectedParser.get();
    // Создаем ClangTool
    ClangTool Tool(OptionsParser.getCompilations(), OptionsParser.getSourcePathList());
    // Запускаем RefactorAction.
    return Tool.run(newFrontendActionFactory<CodeRefactorAction>().get());
}
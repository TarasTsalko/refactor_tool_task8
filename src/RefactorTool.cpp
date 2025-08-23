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
        unsigned RawLoc = Loc.getRawEncoding();

        // Проверяем, не вывели ли мы уже предупреждение для этого базового класса
        if (virtualDtorLocations.find(RawLoc) != virtualDtorLocations.end()) {
            continue;  // уже обработано
        }

        // Добавляем в set, чтобы не обрабатывать снова
        virtualDtorLocations.insert(RawLoc);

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
    } else {
        DiagID = Diag.getCustomDiagID(DiagnosticsEngine::Remark,
                                      "Класс наследуется от базового класса с виртуальным деструктором.\n"
                                      "Деструктор должен быть явно объявлен с использованием спецификатора override.");

        // DiagID = Diag.getCustomDiagID(DiagnosticsEngine::Remark, "Класс наследуется от базового класса с виртуальным
        // деструктором.Деструктор должен быть явно объявлен с использованием спецификатора override.");
        Diag.Report(Class->getLocation(), DiagID);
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

    const bool result = Rewrite.InsertText(InsertLoc, suffix, /*InsertAfter=*/true, /*IndentNewLines=*/true);
    // по документации, то true это ошибка
    if (result)
        llvm::errs() << "Не удалось вставить квалификатор ссылки для переменной цикла '" << LoopVar->getName() << "'\n";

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
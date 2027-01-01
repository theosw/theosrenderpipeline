# Only block rules with actionable fixes. Legacy style suggestions stay out of the log.
$ErrorActionPreference = 'Stop'
Import-Module PSScriptAnalyzer -RequiredVersion 1.24.0
$rules = @('PSAvoidUsingInvokeExpression', 'PSAvoidUsingPlainTextForPassword',
    'PSAvoidUsingConvertToSecureStringWithPlainText', 'PSAvoidUsingEmptyCatchBlock',
    'PSPossibleIncorrectComparisonWithNull', 'PSUseDeclaredVarsMoreThanAssignments',
    'PSUseUsingScopeModifierInNewRunspaces', 'PSAvoidAssignmentToAutomaticVariable')
$issues = foreach ($file in $args) {
    Invoke-ScriptAnalyzer -Path $file -IncludeRule $rules
}
if ($issues) {
    $issues | Format-Table -Wrap
    exit 1
}

package io.github.qilin1066.ridgeracer7;

public final class PhoneRulesTest {
    private static void check(boolean right, String what) {
        if (!right) throw new AssertionError(what);
    }
    public static void main(String[] args) {
        PhoneRules.Focus focus = new PhoneRules.Focus();
        check(!focus.input(), "in front from the start: nothing to tell");
        focus.system(false);
        check(focus.input() && !focus.input(), "a touch while a panel has the focus: told, once");
        focus.system(false);
        check(focus.input(), "the focus lost again: told again");
        focus.system(false);
        focus.system(true);
        check(!focus.input(), "Android gave the focus back itself");
        System.out.println("phone rules: right");
    }
}

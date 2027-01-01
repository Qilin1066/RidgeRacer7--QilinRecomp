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
        check(!PhoneRules.played(axis -> 0.2), "a resting controller isn't play");
        for (int one : new int[] { 0, 1, 15, 16, 17, 18, 22, 23 }) {
            check(PhoneRules.played(axis -> axis == one ? 0.9 : 0), "axis " + one + " is play");
        }
        check(PhoneRules.played(axis -> axis == 0 ? -1 : 0), "to the left too");
        check(!PhoneRules.played(axis -> axis >= 17 ? -1 : 0), "triggers that rest at -1 aren't play");
        System.out.println("phone rules: right");
    }
}

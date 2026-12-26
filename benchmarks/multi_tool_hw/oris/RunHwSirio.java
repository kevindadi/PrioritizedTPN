import org.oristool.analyzer.Succession;
import org.oristool.analyzer.graph.SuccessionGraph;
import org.oristool.analyzer.policy.FIFOPolicy;
import org.oristool.analyzer.stop.IterationsNumberStopCriterion;
import org.oristool.models.pn.PetriStateFeature;
import org.oristool.models.pn.Priority;
import org.oristool.models.tpn.TimedAnalysis;
import org.oristool.models.tpn.TimedStateFeature;
import org.oristool.models.tpn.TimedTransitionFeature;
import org.oristool.petrinet.*;

public class RunHwSirio {
  private static PetriNet buildCase(
      Marking init, int commDelay, int fBcet, int fWcet, int aPrio, int fPrio) {
    PetriNet net = new PetriNet();
    Place aPer = net.addPlace("A_per");
    Place aReady = net.addPlace("A_ready");
    Place bReady = net.addPlace("B_ready");
    Place fReady = net.addPlace("F_ready");
    Place fDone = net.addPlace("F_done");

    Transition aFire = net.addTransition("A_fire");
    aFire.addFeature(new TimedTransitionFeature("20", "20"));
    net.addPrecondition(aPer, aFire);
    net.addPostcondition(aFire, aPer);
    net.addPostcondition(aFire, aReady);

    Transition aExec = net.addTransition("A_exec");
    aExec.addFeature(new TimedTransitionFeature("4", "6"));
    aExec.addFeature(new Priority(aPrio));
    net.addPrecondition(aReady, aExec);

    if (commDelay > 0) {
      Place aToBBuf = net.addPlace("A_to_B_buf");
      net.addPostcondition(aExec, aToBBuf);
      Transition aToB = net.addTransition("A_to_B");
      aToB.addFeature(new TimedTransitionFeature(
          Integer.toString(commDelay), Integer.toString(commDelay)));
      net.addPrecondition(aToBBuf, aToB);
      net.addPostcondition(aToB, bReady);
    } else {
      net.addPostcondition(aExec, bReady);
    }

    Transition bExec = net.addTransition("B_exec");
    bExec.addFeature(new TimedTransitionFeature("2", "3"));
    bExec.addFeature(new Priority(98));
    net.addPrecondition(bReady, bExec);

    Transition fExec = net.addTransition("F_exec");
    fExec.addFeature(new TimedTransitionFeature(
        Integer.toString(fBcet), Integer.toString(fWcet)));
    fExec.addFeature(new Priority(fPrio));
    net.addPrecondition(fReady, fExec);
    net.addPostcondition(fExec, fDone);

    // Highest priority B inhibits both A and F; between A and F, lower waits for higher.
    net.addInhibitorArc(bReady, aExec);
    net.addInhibitorArc(bReady, fExec);
    if (aPrio > fPrio) {
      net.addInhibitorArc(aReady, fExec);
    } else {
      net.addInhibitorArc(fReady, aExec);
    }

    init.setTokens(aPer, 1);
    init.setTokens(aReady, 1);
    init.setTokens(fReady, 1);
    return net;
  }

  private static void runCase(
      String name, int commDelay, int fBcet, int fWcet, int aPrio, int fPrio) {
    Marking initFinite = new Marking();
    PetriNet netFinite = buildCase(initFinite, commDelay, fBcet, fWcet, aPrio, fPrio);
    long t0 = System.nanoTime();
    TimedAnalysis finiteAnalysis = TimedAnalysis.builder()
        .includeAge(false)
        .markRegenerations(false)
        .excludeZeroProb(false)
        .policy(FIFOPolicy::new)
        .stopOn(() -> new IterationsNumberStopCriterion(200))
        .build();
    SuccessionGraph sgFinite = finiteAnalysis.compute(netFinite, initFinite);
    long finiteMs = (System.nanoTime() - t0) / 1_000_000L;

    Marking initAge = new Marking();
    PetriNet netAge = buildCase(initAge, commDelay, fBcet, fWcet, aPrio, fPrio);
    long t1 = System.nanoTime();
    TimedAnalysis ageAnalysis = TimedAnalysis.builder()
        .includeAge(true)
        .markRegenerations(false)
        .excludeZeroProb(false)
        .policy(FIFOPolicy::new)
        .stopOn(() -> new IterationsNumberStopCriterion(25))
        .build();
    SuccessionGraph sgAge = ageAnalysis.compute(netAge, initAge);
    long ageMs = (System.nanoTime() - t1) / 1_000_000L;

    System.out.println("=== CASE " + name + " ===");
    System.out.println("  FiniteSCG: states=" + sgFinite.getNodes().size()
        + ", transitions=" + sgFinite.getSuccessions().size()
        + ", time_ms=" + finiteMs);
    System.out.println("  AgeSCG (iter<=25): states=" + sgAge.getNodes().size()
        + ", transitions=" + sgAge.getSuccessions().size()
        + ", time_ms=" + ageMs);
    boolean fCompleted = false;
    for (Succession s : sgAge.getSuccessions()) {
      String ev = s.getEvent().getName();
      if ("F_exec".equals(ev) || "A_exec".equals(ev)) {
        TimedStateFeature tsf = s.getChild().getFeature(TimedStateFeature.class);
        String dom = tsf != null ? tsf.getDomain().toString().replace("\r", "").replace("\n", "; ") : "?";
        if ("F_exec".equals(ev)) {
          fCompleted = true;
          System.out.println("  F_exec domain: " + dom);
        } else {
          System.out.println("  A_exec domain: " + dom);
        }
      }
    }
    if (!fCompleted) {
      System.out.println("  F_exec never guaranteed/reached within iter<=25 (starvation / unbounded delay).");
    }
  }

  public static void main(String[] args) {
    String target = args.length > 0 ? args[0] : "all";
    if ("all".equals(target) || "hw_zero_comm".equals(target)) {
      runCase("hw_zero_comm", 0, 2, 10, 97, 96);
    }
    if ("all".equals(target) || "hw".equals(target)) {
      runCase("hw", 1, 2, 10, 97, 96);
    }
    if ("all".equals(target) || "hw_comm2".equals(target)) {
      runCase("hw_comm2", 2, 2, 10, 97, 96);
    }
    if ("all".equals(target) || "hw_multi_preempt".equals(target)) {
      runCase("hw_multi_preempt", 1, 12, 14, 97, 96);
    }
    if ("all".equals(target) || "hw_prio_swap".equals(target)) {
      runCase("hw_prio_swap", 1, 2, 10, 96, 97);
    }
    if ("all".equals(target) || "hw_jitter_cancel".equals(target)) {
      runJitterCancel();
    }
  }

  private static PetriNet buildJitterCancelNet(Marking init) {
    PetriNet net = new PetriNet();
    Place h1Off = net.addPlace("H1_off");
    Place h1Per = net.addPlace("H1_per");
    Place h1Jit = net.addPlace("H1_jit");
    Place h1Ready = net.addPlace("H1_ready");
    Place h2Off = net.addPlace("H2_off");
    Place h2Per = net.addPlace("H2_per");
    Place h2Ready = net.addPlace("H2_ready");
    Place lReady = net.addPlace("L_ready");
    Place lDone = net.addPlace("L_done");

    Transition h1OffFire = net.addTransition("H1_offset_fire");
    h1OffFire.addFeature(new TimedTransitionFeature("1", "3"));
    net.addPrecondition(h1Off, h1OffFire);
    net.addPostcondition(h1OffFire, h1Per);
    net.addPostcondition(h1OffFire, h1Ready);

    Transition h1Fire = net.addTransition("H1_fire");
    h1Fire.addFeature(new TimedTransitionFeature("20", "20"));
    net.addPrecondition(h1Per, h1Fire);
    net.addPostcondition(h1Fire, h1Per);
    net.addPostcondition(h1Fire, h1Jit);

    Transition h1JitT = net.addTransition("H1_jitter");
    h1JitT.addFeature(new TimedTransitionFeature("0", "2"));
    net.addPrecondition(h1Jit, h1JitT);
    net.addPostcondition(h1JitT, h1Ready);

    Transition h1Exec = net.addTransition("H1_exec");
    h1Exec.addFeature(new TimedTransitionFeature("2", "2"));
    h1Exec.addFeature(new Priority(99));
    net.addPrecondition(h1Ready, h1Exec);

    Transition h2OffFire = net.addTransition("H2_offset_fire");
    h2OffFire.addFeature(new TimedTransitionFeature("6", "6"));
    net.addPrecondition(h2Off, h2OffFire);
    net.addPostcondition(h2OffFire, h2Per);
    net.addPostcondition(h2OffFire, h2Ready);

    Transition h2Fire = net.addTransition("H2_fire");
    h2Fire.addFeature(new TimedTransitionFeature("20", "20"));
    net.addPrecondition(h2Per, h2Fire);
    net.addPostcondition(h2Fire, h2Per);
    net.addPostcondition(h2Fire, h2Ready);

    Transition h2Exec = net.addTransition("H2_exec");
    h2Exec.addFeature(new TimedTransitionFeature("3", "3"));
    h2Exec.addFeature(new Priority(98));
    net.addPrecondition(h2Ready, h2Exec);
    net.addInhibitorArc(h1Ready, h2Exec);

    Transition lExec = net.addTransition("L_exec");
    lExec.addFeature(new TimedTransitionFeature("6", "6"));
    lExec.addFeature(new Priority(96));
    net.addPrecondition(lReady, lExec);
    net.addPostcondition(lExec, lDone);
    net.addInhibitorArc(h1Ready, lExec);
    net.addInhibitorArc(h2Ready, lExec);

    init.setTokens(h1Off, 1);
    init.setTokens(h2Off, 1);
    init.setTokens(lReady, 1);
    return net;
  }

  private static void runJitterCancel() {
    Marking initFinite = new Marking();
    PetriNet netFinite = buildJitterCancelNet(initFinite);
    long t0 = System.nanoTime();
    SuccessionGraph sgFinite = TimedAnalysis.builder()
        .includeAge(false)
        .markRegenerations(false)
        .excludeZeroProb(false)
        .policy(FIFOPolicy::new)
        .stopOn(() -> new IterationsNumberStopCriterion(200))
        .build()
        .compute(netFinite, initFinite);
    long finiteMs = (System.nanoTime() - t0) / 1_000_000L;

    Marking initAge = new Marking();
    PetriNet netAge = buildJitterCancelNet(initAge);
    long t1 = System.nanoTime();
    SuccessionGraph sgAge = TimedAnalysis.builder()
        .includeAge(true)
        .markRegenerations(false)
        .excludeZeroProb(false)
        .policy(FIFOPolicy::new)
        .stopOn(() -> new IterationsNumberStopCriterion(25))
        .build()
        .compute(netAge, initAge);
    long ageMs = (System.nanoTime() - t1) / 1_000_000L;

    System.out.println("=== CASE hw_jitter_cancel ===");
    System.out.println("  FiniteSCG: states=" + sgFinite.getNodes().size()
        + ", transitions=" + sgFinite.getSuccessions().size()
        + ", time_ms=" + finiteMs);
    System.out.println("  AgeSCG (iter<=25): states=" + sgAge.getNodes().size()
        + ", transitions=" + sgAge.getSuccessions().size()
        + ", time_ms=" + ageMs);
    boolean lCompleted = false;
    for (Succession s : sgAge.getSuccessions()) {
      if ("L_exec".equals(s.getEvent().getName())) {
        lCompleted = true;
        TimedStateFeature tsf = s.getChild().getFeature(TimedStateFeature.class);
        String dom = tsf != null ? tsf.getDomain().toString().replace("\r", "").replace("\n", "; ") : "?";
        System.out.println("  L_exec domain: " + dom);
      }
    }
    if (!lCompleted) {
      System.out.println("  L_exec never reached within iter<=25 (Reset-clock starvation).");
    }
  }
}

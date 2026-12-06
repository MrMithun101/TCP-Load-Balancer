resource "aws_ssm_document" "deploy" {
  name          = "${var.project}-deploy"
  document_type = "Command"
  content = jsonencode({
    schemaVersion = "2.2"
    description   = "Install a checksum-verified TCP load balancer release"
    parameters = {
      ReleaseKey = { type = "String", allowedPattern = "^releases/[a-f0-9]{64}[.]tgz$" }
      Sha256     = { type = "String", allowedPattern = "^[a-f0-9]{64}$" }
    }
    mainSteps = [{
      action = "aws:runShellScript", name = "deploy"
      inputs = { timeoutSeconds = "1200", runCommand = ["/usr/local/sbin/tcp-lb-deploy '{{ ReleaseKey }}' '{{ Sha256 }}'"] }
    }]
  })
}
resource "aws_iam_role" "github" {
  count       = var.github_oidc_provider_arn == "" ? 0 : 1
  name_prefix = "${var.project}-github-"
  assume_role_policy = jsonencode({
    Version = "2012-10-17"
    Statement = [{
      Effect    = "Allow", Action = "sts:AssumeRoleWithWebIdentity"
      Principal = { Federated = var.github_oidc_provider_arn }
      Condition = { StringEquals = {
        "token.actions.githubusercontent.com:aud" = "sts.amazonaws.com"
        "token.actions.githubusercontent.com:sub" = var.github_oidc_subject
      } }
    }]
  })
  lifecycle {
    precondition {
      condition     = length(var.github_oidc_subject) > 0 && endswith(var.github_oidc_subject, ":environment:production")
      error_message = "Set the exact OIDC sub claim for the production GitHub environment."
    }
  }
}
resource "aws_iam_role_policy" "github" {
  count = length(aws_iam_role.github)
  role  = aws_iam_role.github[0].id
  policy = jsonencode({
    Version = "2012-10-17"
    Statement = [
      { Effect = "Allow", Action = ["s3:PutObject"], Resource = "${aws_s3_bucket.releases.arn}/releases/*" },
      { Effect = "Allow", Action = ["ssm:SendCommand"], Resource = aws_ssm_document.deploy.arn },
      { Effect = "Allow", Action = ["ssm:SendCommand"],
      Resource = [for instance in concat(aws_instance.backend, [aws_instance.proxy]) : instance.arn] },
      { Effect = "Allow", Action = ["ssm:GetCommandInvocation"], Resource = "*" }
    ]
  })
}
